#include "signaling_session.h"

#include "api_response.h"
#include "error_code.h"
#include "media_source_manager.h"
#include "nlohmann/json.hpp"
#include "spdlog/spdlog.h"
#include "webrtc_transport.h"
#include "webrtc_transport_manager.h"

#include <string>
#include <chrono>
#include <sstream>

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

  nlohmann::json response_json;

  std::string target = request_.target;
  if (target == "/stats") {
    if (request_.GetMethod() == simple_http::Method::GET) {
      size_t active_streams = MediaSourceManager::GetInstance().GetActiveStreamCount();
      size_t active_clients = WebrtcTransportManager::GetInstance().GetActiveClientCount();
      uint64_t total_packets = MediaSourceManager::GetInstance().GetTotalPacketCount();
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
  } else if (target == "/play") {
    if (request_.GetMethod() == simple_http::Method::POST) {
      try {
        nlohmann::json json = nlohmann::json::parse(request_.GetBody());
        
        if (!json.contains("streamId") || !json.contains("offer")) {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing streamId or offer");
        } else {
          auto media_source = MediaSourceManager::GetInstance().Query(json["streamId"]);
          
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
  } else if (request_.TargetStartsWith("/streams")) {
    if (request_.GetMethod() == simple_http::Method::GET) {
      response_json = webrtc_server::CreateSuccessResponse(
          MediaSourceManager::GetInstance().List());
    } else if (request_.GetMethod() == simple_http::Method::POST) {
      try {
        nlohmann::json req_json = nlohmann::json::parse(request_.GetBody());
        
        if (!req_json.contains("url")) {
          response_json = webrtc_server::CreateErrorResponse(
              webrtc_server::ErrorCode::INVALID_PARAMETER, "Missing url parameter");
        } else {
          std::string url = req_json["url"];
          auto result = MediaSourceManager::GetInstance().Add(url);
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
        MediaSourceManager::GetInstance().Remove(id);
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
