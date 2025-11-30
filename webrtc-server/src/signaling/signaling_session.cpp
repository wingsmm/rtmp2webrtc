#include "signaling_session.h"

#include "core/api_response.h"
#include "core/error_code.h"
#include "rtmp/rtmp_manager.h"
#include "recorder/file_recorder.h"
#include "recorder/file_recorder_manager.h"
#include "media/composite_observer.h"
#include "server_config.h"
#include "nlohmann/json.hpp"
#include "spdlog/spdlog.h"
#include "webrtc_transport.h"
#include "webrtc_transport_manager.h"
#include "media/webrtc_media_source_manager.h"

#include <string>
#include <chrono>
#include <sstream>
#include <map>
#include <memory>

// Take ownership of the stream
SignalingSession::SignalingSession(tcp::socket&& socket)
    : socket_(std::move(socket)) {}

// Start the asynchronous operation
void SignalingSession::Run() {
  DoRead();
}

void SignalingSession::DoRead() {
  // Make the request empty before reading
  request_ = {};
  buffer_.consume(buffer_.size());  // Clear buffer

  // Read until we get a complete HTTP request (until \r\n\r\n)
  asio::async_read_until(socket_, buffer_, "\r\n\r\n",
      [self = shared_from_this()](asio::error_code ec, std::size_t bytes_transferred) {
        self->OnRead(ec, bytes_transferred);
      });
}

void SignalingSession::OnRead(asio::error_code ec, std::size_t bytes_transferred) {
  (void)bytes_transferred;

  if (ec == asio::error::eof) {
    return DoClose();
  }

  if (ec) {
    spdlog::error("Signal session read failed. err = {}", ec.message());
    return;
  }

  // Extract the request data from buffer
  std::istream request_stream(&buffer_);
  std::ostringstream request_oss;
  request_oss << request_stream.rdbuf();
  std::string request_str = request_oss.str();

  // Check for Content-Length header to read body
  if (simple_http::Parser::ParseRequest(request_str, request_)) {
    // Check if there's a body to read
    auto content_length_it = request_.headers.find("content-length");
    if (content_length_it != request_.headers.end()) {
      size_t content_length = std::stoul(content_length_it->second);
      if (content_length > 0 && request_.body.size() < content_length) {
        // Read remaining body
        size_t remaining = content_length - request_.body.size();
        asio::async_read(socket_, buffer_, asio::transfer_exactly(remaining),
            [self = shared_from_this(), content_length](asio::error_code ec, std::size_t) {
              if (!ec) {
                std::istream body_stream(&self->buffer_);
                std::ostringstream body_oss;
                body_oss << body_stream.rdbuf();
                self->request_.body += body_oss.str();
                self->HandleRequest();
              } else {
                self->DoClose();
              }
            });
        return;
      }
    }
    
    // No body or body already complete, handle request
    HandleRequest();
  } else {
    spdlog::error("Failed to parse HTTP request");
    DoClose();
  }
}

void SignalingSession::HandleRequest() {
  // Print request info
  std::string method_str = "UNKNOWN";
  if (request_.GetMethod() == simple_http::Method::GET) method_str = "GET";
  else if (request_.GetMethod() == simple_http::Method::POST) method_str = "POST";
  else if (request_.GetMethod() == simple_http::Method::DELETE) method_str = "DELETE";
  else if (request_.GetMethod() == simple_http::Method::OPTIONS) method_str = "OPTIONS";
  
  spdlog::info("Request target: {}", request_.GetTarget());
  spdlog::info("Request method: {}", method_str);
  
  // Print headers
  for (const auto& [key, value] : request_.headers) {
    spdlog::info("Request header [{}]: {}", key, value);
  }
  
  // Print body if present
  if (!request_.GetBody().empty()) {
    spdlog::info("Request body: {}", request_.GetBody());
  }

  // Handle CORS preflight (OPTIONS) request
  if (request_.GetMethod() == simple_http::Method::OPTIONS) {
    response_ = {};
    response_.status_code = 200;
    response_.status_text = "OK";
    response_.SetHeader("Server", "WebrtcStreamServer/1.0");
    response_.SetHeader("Access-Control-Allow-Origin", "*");
    response_.SetHeader("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
    response_.SetHeader("Access-Control-Allow-Headers", "Content-Type");
    response_.SetHeader("Access-Control-Max-Age", "86400");  // 24 hours
    response_.SetBody("");
    
    std::string response_str = simple_http::Parser::SerializeResponse(response_);
    asio::async_write(socket_, asio::buffer(response_str),
        [self = shared_from_this()](asio::error_code ec, std::size_t bytes_transferred) {
          (void)bytes_transferred;
          self->OnWrite(ec);
        });
    return;
  }

  nlohmann::json response_json;

  std::string target = request_.target;
  if (target == "/stats") {
    if (request_.GetMethod() == simple_http::Method::GET) {
      size_t active_streams = RtmpManager::GetInstance().GetActivePullerCount();
      size_t active_clients = WebrtcTransportManager::GetInstance().GetActiveClientCount();
      uint64_t total_packets = RtmpManager::GetInstance().GetTotalPacketCount();
      uint64_t total_rtp_packets = WebrtcTransportManager::GetInstance().GetTotalRtpPacketCount();
      uint64_t average_delay_ms = WebrtcTransportManager::GetInstance().GetAverageDelayMs();
      
      nlohmann::json stats_data;
      stats_data["activeStreams"] = active_streams;
      stats_data["activeClients"] = active_clients;
      stats_data["totalPackets"] = total_packets;
      stats_data["totalRtpPackets"] = total_rtp_packets;
      stats_data["averageDelayMs"] = average_delay_ms;
      
      response_json = webrtc_server::CreateSuccessResponse(stats_data);
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (target == "/relay/play") {
    // webrtc2webrtc 拉流端：连接到 WebRTC 推流源
    if (request_.GetMethod() == simple_http::Method::POST) {
      try {
        nlohmann::json json = nlohmann::json::parse(request_.GetBody());
        
        if (!json.contains("streamId") || !json.contains("offer")) {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing streamId or offer");
        } else {
          auto media_source = WebrtcMediaSourceManager::GetInstance().QuerySource(json["streamId"]);
          
          if (media_source && media_source->HasPublisher()) {
            auto webrtc_transport = std::make_shared<WebrtcTransport>(json["streamId"]);
            if (webrtc_transport->SetOffer(json["offer"]) && webrtc_transport->Start()) {
              // webrtc2webrtc 中继模式：同步推流端的视频 SSRC 到 Answer SDP
              uint32_t publisher_ssrc = media_source->GetPublisherVideoSsrc();
              if (publisher_ssrc == 0) {
                constexpr uint32_t kSsrcWaitTimeoutMs = 800;
                spdlog::warn("[W2R_RELAY] /relay/play: Publisher video SSRC not ready, waiting up to {} ms (streamId: {})",
                             kSsrcWaitTimeoutMs, json["streamId"].get<std::string>());
                publisher_ssrc = media_source->WaitForPublisherVideoSsrc(kSsrcWaitTimeoutMs);
              }

              if (publisher_ssrc != 0) {
                webrtc_transport->SetForcedVideoSsrc(publisher_ssrc);
                spdlog::info("[W2R_RELAY] /relay/play: Synchronized publisher video SSRC {} to viewer (streamId: {})", 
                             publisher_ssrc, json["streamId"].get<std::string>());
              } else {
                spdlog::warn("[W2R_RELAY] /relay/play: Publisher video SSRC still unavailable after waiting, using default (streamId: {})", 
                             json["streamId"].get<std::string>());
              }
              
              spdlog::info("[W2R_RELAY] /relay/play: Registering RTP observer for streamId: {} (direct RTP forwarding mode)", json["streamId"].get<std::string>());
              // webrtc2webrtc 中继模式：注册为 RTP 观察者，直接转发 RTP 包（不解包）
              media_source->RegisterRtpObserver(webrtc_transport.get());
              // 保存媒体源引用，以便析构时注销观察者
              webrtc_transport->SetMediaSourceAsRtpObserver(media_source.get());
              auto sdp = webrtc_transport->CreateAnswer();
              if (!sdp.empty()) {
                WebrtcTransportManager::GetInstance().Add(webrtc_transport);
                response_json = webrtc_server::CreateSuccessResponse({{"answer", sdp}});
                spdlog::info("[W2R_RELAY] WebRTC relay play request successful, streamId: {}, answer SDP generated, observer registered", json["streamId"].get<std::string>());
              } else {
                response_json = webrtc_server::CreateErrorResponse(
                    webrtc_server::ErrorCode::WEBRTC_ANSWER_FAILED);
              }
            } else {
              spdlog::error("WebrtcTransport SetOffer or Start failed for relay play");
              response_json = webrtc_server::CreateErrorResponse(
                  webrtc_server::ErrorCode::WEBRTC_START_FAILED);
            }
          } else {
            spdlog::error("WebRTC media source not found or has no publisher, streamId: {}", json["streamId"].get<std::string>());
            response_json = webrtc_server::CreateErrorResponse(
                webrtc_server::ErrorCode::STREAM_NOT_FOUND);
          }
        }
      } catch (const nlohmann::json::exception& e) {
        spdlog::error("Failed to parse JSON: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::JSON_PARSE_ERROR, e.what());
      } catch (const std::exception& e) {
        spdlog::error("Unexpected error: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INTERNAL_ERROR, e.what());
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (target == "/play") {
    if (request_.GetMethod() == simple_http::Method::POST) {
      try {
        nlohmann::json json = nlohmann::json::parse(request_.GetBody());
        
        if (!json.contains("streamId") || !json.contains("offer")) {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing streamId or offer");
        } else {
          auto media_source = RtmpManager::GetInstance().QueryPuller(json["streamId"]);
          
          if (media_source) {
            auto webrtc_transport = std::make_shared<WebrtcTransport>(json["streamId"]);
            if (webrtc_transport->SetOffer(json["offer"]) && webrtc_transport->Start()) {
              media_source->RegisterObserver(webrtc_transport.get());
              auto sdp = webrtc_transport->CreateAnswer();
              if (!sdp.empty()) {
                WebrtcTransportManager::GetInstance().Add(webrtc_transport);
                response_json = webrtc_server::CreateSuccessResponse({{"answer", sdp}});
                spdlog::info("WebRTC play request successful, answer SDP generated");
              } else {
                response_json = webrtc_server::CreateErrorResponse(
                    webrtc_server::ErrorCode::WEBRTC_ANSWER_FAILED);
              }
            } else {
              spdlog::error("WebrtcTransport SetOffer or Start failed");
              response_json = webrtc_server::CreateErrorResponse(
                  webrtc_server::ErrorCode::WEBRTC_START_FAILED);
            }
          } else {
            spdlog::error("Media source not found for streamId: {}", json["streamId"].get<std::string>());
            response_json = webrtc_server::CreateErrorResponse(
                webrtc_server::ErrorCode::STREAM_NOT_FOUND);
          }
        }
      } catch (const nlohmann::json::exception& e) {
        spdlog::error("Failed to parse JSON: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::JSON_PARSE_ERROR, e.what());
      } catch (const std::exception& e) {
        spdlog::error("Unexpected error: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INTERNAL_ERROR, e.what());
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (target == "/publish") {
    if (request_.GetMethod() == simple_http::Method::POST) {
      spdlog::info("[W2R_DEBUG] /publish API called");
      try {
        nlohmann::json json = nlohmann::json::parse(request_.GetBody());
        spdlog::info("[W2R_DEBUG] /publish: JSON parsed, has offer: {}, has rtmpUrl: {}", 
                     json.contains("offer"), json.contains("rtmpUrl"));
        
        if (!json.contains("offer") || !json.contains("rtmpUrl")) {
          spdlog::warn("[W2R_DEBUG] /publish: Missing offer or rtmpUrl");
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing offer or rtmpUrl");
        } else {
          std::string rtmp_url = json["rtmpUrl"];
          std::string offer_sdp = json["offer"];
          spdlog::info("[W2R_DEBUG] /publish: RTMP URL: {}, Offer SDP length: {}", 
                       rtmp_url, offer_sdp.length());
          
          // 创建 RTMP 推流器
          auto pusher_id = RtmpManager::GetInstance().AddPusher(rtmp_url);
          if (!pusher_id) {
            spdlog::error("[W2R_DEBUG] /publish: Failed to create RTMP pusher for URL: {}", rtmp_url);
            response_json = webrtc_server::CreateErrorResponse(
                webrtc_server::ErrorCode::STREAM_ADD_FAILED, "Failed to create RTMP pusher");
          } else {
            spdlog::info("[W2R_DEBUG] /publish: RTMP pusher created, pusherId: {}", *pusher_id);
            // 获取推流器
            auto pusher = RtmpManager::GetInstance().QueryPusher(*pusher_id);
            if (!pusher) {
              spdlog::error("[W2R_DEBUG] /publish: Failed to get RTMP pusher for ID: {}", *pusher_id);
              response_json = webrtc_server::CreateErrorResponse(
                  webrtc_server::ErrorCode::STREAM_ADD_FAILED, "Failed to get RTMP pusher");
            } else {
              spdlog::info("[W2R_DEBUG] /publish: Creating WebrtcTransport, pusherId: {}", *pusher_id);
              // 创建 WebRTC 传输（作为接收端）
              auto webrtc_transport = std::make_shared<WebrtcTransport>(*pusher_id);
              spdlog::info("[W2R_DEBUG] /publish: Calling SetOffer");
              if (webrtc_transport->SetOffer(json["offer"]) && webrtc_transport->Start()) {
                spdlog::info("[W2R_DEBUG] /publish: SetOffer and Start successful, registering observer");
                
                // 创建复合观察者，支持 RTMP 推流和可选的文件录制
                auto composite_observer = std::make_shared<CompositeObserver>(pusher.get());
                webrtc_transport->RegisterRtpReceiverObserver(composite_observer.get());
                
                // 保存 composite_observer 的 shared_ptr 到 FileRecorderManager，确保生命周期
                // 使用 void* 避免循环依赖
                FileRecorderManager::GetInstance().SetCompositeObserver(*pusher_id, 
                  std::static_pointer_cast<void>(composite_observer));
                
                // 如果启用自动录制（配置项），则自动开始录制
                if (ServerConfig::GetInstance().GetEnableFileRecording()) {
                  std::string record_path = ServerConfig::GetInstance().GetRecordFilePath();
                  if (FileRecorderManager::GetInstance().StartRecording(*pusher_id, rtmp_url, record_path)) {
                    auto recorder = FileRecorderManager::GetInstance().Query(*pusher_id);
                    if (recorder) {
                      composite_observer->SetRecorder(recorder.get());
                    }
                  }
                }
                spdlog::info("[W2R_DEBUG] /publish: Creating answer SDP");
                auto sdp = webrtc_transport->CreateAnswer();
                if (!sdp.empty()) {
                  spdlog::info("[W2R_DEBUG] /publish: Answer SDP created, length: {}", sdp.length());
                  WebrtcTransportManager::GetInstance().Add(webrtc_transport);
                  response_json = webrtc_server::CreateSuccessResponse({
                    {"answer", sdp},
                    {"pusherId", *pusher_id}
                  });
                  spdlog::info("[W2R_DEBUG] /publish: WebRTC publish request successful, pusherId: {}, rtmpUrl: {}", 
                               *pusher_id, rtmp_url);
                } else {
                  spdlog::error("[W2R_DEBUG] /publish: Failed to create answer SDP");
                  // 如果创建 answer 失败，清理推流器
                  RtmpManager::GetInstance().RemovePusher(*pusher_id);
                  response_json = webrtc_server::CreateErrorResponse(
                      webrtc_server::ErrorCode::WEBRTC_ANSWER_FAILED);
                }
              } else {
                spdlog::error("[W2R_DEBUG] /publish: WebrtcTransport SetOffer or Start failed");
                // 如果启动失败，清理推流器
                RtmpManager::GetInstance().RemovePusher(*pusher_id);
                response_json = webrtc_server::CreateErrorResponse(
                    webrtc_server::ErrorCode::WEBRTC_START_FAILED);
              }
            }
          }
        }
      } catch (const nlohmann::json::exception& e) {
        spdlog::error("Failed to parse JSON: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::JSON_PARSE_ERROR, e.what());
      } catch (const std::exception& e) {
        spdlog::error("Unexpected error: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INTERNAL_ERROR, e.what());
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (target == "/relay/publish") {
    // webrtc2webrtc 推流端：创建 WebRTC 媒体源
    if (request_.GetMethod() == simple_http::Method::POST) {
      spdlog::info("[W2R_DEBUG] /relay/publish API called");
      try {
        nlohmann::json json = nlohmann::json::parse(request_.GetBody());
        
        if (!json.contains("offer")) {
          spdlog::warn("[W2R_DEBUG] /relay/publish: Missing offer");
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing offer");
        } else {
          std::string offer_sdp = json["offer"];
          std::string stream_id = json.value("streamId", "");  // streamId 可选，为空则自动生成
          
          spdlog::info("[W2R_DEBUG] /relay/publish: Offer SDP length: {}, streamId: {}", 
                       offer_sdp.length(), stream_id.empty() ? "(auto)" : stream_id);
          
          // 创建或获取媒体源
          std::string source_id = WebrtcMediaSourceManager::GetInstance().AddSource(stream_id);
          auto media_source = WebrtcMediaSourceManager::GetInstance().QuerySource(source_id);
          
          if (!media_source) {
            spdlog::error("[W2R_DEBUG] /relay/publish: Failed to create media source");
            response_json = webrtc_server::CreateErrorResponse(
                webrtc_server::ErrorCode::STREAM_ADD_FAILED, "Failed to create media source");
          } else {
            spdlog::info("[W2R_DEBUG] /relay/publish: Creating WebrtcTransport, streamId: {}", source_id);
            // 创建 WebRTC 传输（作为接收端/推流端）
            auto webrtc_transport = std::make_shared<WebrtcTransport>(source_id);
            spdlog::info("[W2R_DEBUG] /relay/publish: Calling SetOffer");
            if (webrtc_transport->SetOffer(offer_sdp) && webrtc_transport->Start()) {
              spdlog::info("[W2R_DEBUG] /relay/publish: SetOffer and Start successful, setting media source");
              
              // 设置媒体源，让 WebrtcTransport 转发媒体包给它
              webrtc_transport->SetMediaSource(media_source.get());
              media_source->SetPublisher(webrtc_transport);
              
              auto sdp = webrtc_transport->CreateAnswer();
              if (!sdp.empty()) {
                WebrtcTransportManager::GetInstance().Add(webrtc_transport);
                response_json = webrtc_server::CreateSuccessResponse({
                  {"answer", sdp},
                  {"streamId", source_id}
                });
                spdlog::info("[W2R_DEBUG] /relay/publish: WebRTC relay publish request successful, streamId: {}", source_id);
              } else {
                spdlog::error("[W2R_DEBUG] /relay/publish: Failed to create answer SDP");
                WebrtcMediaSourceManager::GetInstance().RemoveSource(source_id);
                response_json = webrtc_server::CreateErrorResponse(
                    webrtc_server::ErrorCode::WEBRTC_ANSWER_FAILED);
              }
            } else {
              spdlog::error("[W2R_DEBUG] /relay/publish: WebrtcTransport SetOffer or Start failed");
              WebrtcMediaSourceManager::GetInstance().RemoveSource(source_id);
              response_json = webrtc_server::CreateErrorResponse(
                  webrtc_server::ErrorCode::WEBRTC_START_FAILED);
            }
          }
        }
      } catch (const nlohmann::json::exception& e) {
        spdlog::error("Failed to parse JSON: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::JSON_PARSE_ERROR, e.what());
      } catch (const std::exception& e) {
        spdlog::error("Unexpected error: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INTERNAL_ERROR, e.what());
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (target == "/relay/publish/stop") {
    // webrtc2webrtc 停止推流
    if (request_.GetMethod() == simple_http::Method::POST) {
      try {
        nlohmann::json json = nlohmann::json::parse(request_.GetBody());
        
        if (!json.contains("streamId")) {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing streamId");
        } else {
          std::string stream_id = json["streamId"];
          spdlog::info("[W2R_RELAY] /relay/publish/stop: Stopping publish, streamId: {}", stream_id);
          
          // 查找媒体源
          auto media_source = WebrtcMediaSourceManager::GetInstance().QuerySource(stream_id);
          if (!media_source) {
            spdlog::warn("[W2R_RELAY] /relay/publish/stop: Media source not found, streamId: {}", stream_id);
            response_json = webrtc_server::CreateErrorResponse(
                webrtc_server::ErrorCode::STREAM_NOT_FOUND, "Media source not found");
          } else {
            // 通知所有观看端媒体源已结束
            media_source->OnMediaSourceEnd();
            
            // 移除推流端的 WebrtcTransport
            bool removed = WebrtcTransportManager::GetInstance().RemoveByStreamId(stream_id);
            
            // 移除媒体源
            WebrtcMediaSourceManager::GetInstance().RemoveSource(stream_id);
            
            if (removed) {
              response_json = webrtc_server::CreateSuccessResponse({
                {"message", "Publish stopped"},
                {"streamId", stream_id}
              });
              spdlog::info("[W2R_RELAY] /relay/publish/stop: Successfully stopped publish, streamId: {}", stream_id);
            } else {
              response_json = webrtc_server::CreateSuccessResponse({
                {"message", "Publish stopped (transport not found, but media source removed)"},
                {"streamId", stream_id}
              });
              spdlog::warn("[W2R_RELAY] /relay/publish/stop: Transport not found, but media source removed, streamId: {}", stream_id);
            }
          }
        }
      } catch (const nlohmann::json::exception& e) {
        spdlog::error("Failed to parse JSON: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::JSON_PARSE_ERROR, e.what());
      } catch (const std::exception& e) {
        spdlog::error("Unexpected error: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INTERNAL_ERROR, e.what());
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (target == "/relay/play/stop") {
    // webrtc2webrtc 停止拉流
    if (request_.GetMethod() == simple_http::Method::POST) {
      try {
        nlohmann::json json = nlohmann::json::parse(request_.GetBody());
        
        if (!json.contains("streamId")) {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing streamId");
        } else {
          std::string stream_id = json["streamId"];
          spdlog::info("[W2R_RELAY] /relay/play/stop: Stopping play, streamId: {}", stream_id);
          
          // 查找媒体源
          auto media_source = WebrtcMediaSourceManager::GetInstance().QuerySource(stream_id);
          if (!media_source) {
            spdlog::warn("[W2R_RELAY] /relay/play/stop: Media source not found, streamId: {}", stream_id);
            response_json = webrtc_server::CreateErrorResponse(
                webrtc_server::ErrorCode::STREAM_NOT_FOUND, "Media source not found");
          } else {
            // 移除观看端的 WebrtcTransport（会自动从媒体源注销 RTP 观察者）
            bool removed = WebrtcTransportManager::GetInstance().RemoveByStreamId(stream_id);
            
            if (removed) {
              response_json = webrtc_server::CreateSuccessResponse({
                {"message", "Play stopped"},
                {"streamId", stream_id}
              });
              spdlog::info("[W2R_RELAY] /relay/play/stop: Successfully stopped play, streamId: {}", stream_id);
            } else {
              response_json = webrtc_server::CreateErrorResponse(
                  webrtc_server::ErrorCode::STREAM_NOT_FOUND, "Transport not found");
              spdlog::warn("[W2R_RELAY] /relay/play/stop: Transport not found, streamId: {}", stream_id);
            }
          }
        }
      } catch (const nlohmann::json::exception& e) {
        spdlog::error("Failed to parse JSON: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::JSON_PARSE_ERROR, e.what());
      } catch (const std::exception& e) {
        spdlog::error("Unexpected error: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INTERNAL_ERROR, e.what());
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (target.find("/publish/") == 0 && target.find("/record/start") != std::string::npos) {
    // /publish/{pusherId}/record/start
    if (request_.GetMethod() == simple_http::Method::POST) {
      try {
        // 提取 pusherId
        size_t pusher_id_start = strlen("/publish/");
        size_t pusher_id_end = target.find("/record/start");
        if (pusher_id_end == std::string::npos || pusher_id_start >= pusher_id_end) {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Invalid pusherId in path");
        } else {
          std::string pusher_id = target.substr(pusher_id_start, pusher_id_end - pusher_id_start);
          
          // 获取 RTMP URL 和录制路径
          nlohmann::json req_json = nlohmann::json::parse(request_.GetBody());
          std::string rtmp_url = req_json.contains("rtmpUrl") ? req_json["rtmpUrl"].get<std::string>() : "";
          std::string record_path = req_json.contains("recordPath") 
              ? req_json["recordPath"].get<std::string>() 
              : ServerConfig::GetInstance().GetRecordFilePath();
          
          // 如果没有提供 rtmpUrl，从 pusher 获取
          if (rtmp_url.empty()) {
            auto pusher = RtmpManager::GetInstance().QueryPusher(pusher_id);
            if (pusher) {
              rtmp_url = pusher->Url();
            }
          }
          
          if (FileRecorderManager::GetInstance().StartRecording(pusher_id, rtmp_url, record_path)) {
            // 更新 CompositeObserver 的 recorder
            auto recorder = FileRecorderManager::GetInstance().Query(pusher_id);
            auto observer = FileRecorderManager::GetInstance().GetCompositeObserver(pusher_id);
            if (recorder && observer) {
              // 将 void* 转换为 CompositeObserver
              std::shared_ptr<CompositeObserver> composite = std::static_pointer_cast<CompositeObserver>(observer);
              if (composite) {
                composite->SetRecorder(recorder.get());
              }
            }
            
            response_json = webrtc_server::CreateSuccessResponse({
              {"message", "Recording started"},
              {"pusherId", pusher_id},
              {"filePath", recorder ? recorder->FilePath() : ""}
            });
          } else {
            response_json = webrtc_server::CreateErrorResponse(
                webrtc_server::ErrorCode::INTERNAL_ERROR, "Failed to start recording");
          }
        }
      } catch (const nlohmann::json::exception& e) {
        spdlog::error("Failed to parse JSON: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::JSON_PARSE_ERROR, e.what());
      } catch (const std::exception& e) {
        spdlog::error("Unexpected error: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INTERNAL_ERROR, e.what());
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (target.find("/publish/") == 0 && target.find("/record/stop") != std::string::npos) {
    // /publish/{pusherId}/record/stop
    if (request_.GetMethod() == simple_http::Method::POST) {
      // 提取 pusherId
      size_t pusher_id_start = strlen("/publish/");
      size_t pusher_id_end = target.find("/record/stop");
      if (pusher_id_end == std::string::npos || pusher_id_start >= pusher_id_end) {
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INVALID_PARAMETER, "Invalid pusherId in path");
      } else {
        std::string pusher_id = target.substr(pusher_id_start, pusher_id_end - pusher_id_start);
        
        if (FileRecorderManager::GetInstance().StopRecording(pusher_id)) {
          // 更新 CompositeObserver 的 recorder（设置为 nullptr）
          auto observer = FileRecorderManager::GetInstance().GetCompositeObserver(pusher_id);
          if (observer) {
            // 将 void* 转换为 CompositeObserver
            std::shared_ptr<CompositeObserver> composite = std::static_pointer_cast<CompositeObserver>(observer);
            if (composite) {
              composite->SetRecorder(nullptr);
            }
          }
          
          response_json = webrtc_server::CreateSuccessResponse({
            {"message", "Recording stopped"},
            {"pusherId", pusher_id}
          });
        } else {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INTERNAL_ERROR, "Failed to stop recording or not recording");
        }
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else if (request_.TargetStartsWith("/streams")) {
    if (request_.GetMethod() == simple_http::Method::GET) {
      response_json = webrtc_server::CreateSuccessResponse(
          RtmpManager::GetInstance().ListPullers());
    } else if (request_.GetMethod() == simple_http::Method::POST) {
      try {
        nlohmann::json req_json = nlohmann::json::parse(request_.GetBody());
        
        if (!req_json.contains("url")) {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing url parameter");
        } else {
          std::string url = req_json["url"];
          auto result = RtmpManager::GetInstance().AddPuller(url);
          if (result) {
            response_json = webrtc_server::CreateSuccessResponse({{"id", *result}});
          } else {
            response_json = webrtc_server::CreateErrorResponse(
                webrtc_server::ErrorCode::STREAM_ADD_FAILED);
          }
        }
      } catch (const nlohmann::json::exception& e) {
        spdlog::error("Failed to parse JSON: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::JSON_PARSE_ERROR, e.what());
      } catch (const std::exception& e) {
        spdlog::error("Unexpected error: {}", e.what());
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INTERNAL_ERROR, e.what());
      }
    } else if (request_.GetMethod() == simple_http::Method::DELETE) {
      auto pos = target.find("/streams/");
      if (pos == std::string::npos) {
        response_json = webrtc_server::CreateErrorResponse(
            webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing stream ID in path");
      } else {
        auto id = target.substr(pos + strlen("/streams/"));
        RtmpManager::GetInstance().RemovePuller(id);
        response_json = webrtc_server::CreateSuccessResponse();
      }
    } else {
      response_json = webrtc_server::CreateErrorResponse(
          webrtc_server::ErrorCode::METHOD_NOT_ALLOWED);
    }
  } else {
    response_json = webrtc_server::CreateErrorResponse(
        webrtc_server::ErrorCode::NOT_FOUND);
  }

  // Build response
  response_ = {};
  response_.SetHeader("Server", "WebrtcStreamServer/1.0");
  response_.SetHeader("Content-Type", "application/json");
  response_.SetHeader("Access-Control-Allow-Origin", "*");
  response_.SetHeader("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
  response_.SetHeader("Access-Control-Allow-Headers", "Content-Type");
  response_.SetBody(response_json.dump());
  
  if (!request_.KeepAlive()) {
    response_.need_eof = true;
  }

  // Send response
  std::string response_str = simple_http::Parser::SerializeResponse(response_);
  asio::async_write(socket_, asio::buffer(response_str),
      [self = shared_from_this()](asio::error_code ec, std::size_t bytes_transferred) {
        (void)bytes_transferred;
        self->OnWrite(ec);
      });
}

void SignalingSession::OnWrite(asio::error_code ec) {
  if (ec) {
    spdlog::error("Signaling session write failed. err = {}", ec.message());
    return;
  }

  if (response_.NeedEof()) {
    return DoClose();
  }

  // Read another request
  DoRead();
}

void SignalingSession::DoClose() {
  // Send a TCP shutdown
  asio::error_code ec;
  socket_.shutdown(tcp::socket::shutdown_send, ec);
  // At this point the connection is closed gracefully
}
