#include "webrtc_transport.h"

#include <vector>

#include "sdptransform/json.hpp"
#include "sdptransform/sdptransform.hpp"
#include "dtls_context.h"
#include "rtmp/rtmp_manager.h"
#include "webrtc_transport_manager.h"
#include "server_config.h"
#include "stun_message.h"
#include "shared_udp_socket.h"
#include "utils.h"
#include "byte_buffer.h"
#include "rtp_packet.h"
#include "media/webrtc_media_source.h"
#include "media/webrtc_media_source_manager.h"

// 全局变量：控制日志打印频率
static const int kLogVideoPacketInterval = 300;   // 视频包打印间隔
static const int kLogAudioPacketInterval = 1000;  // 音频包打印间隔
static const int kLogRtpPacketInterval = 1000;    // RTP包打印间隔

WebrtcTransport::WebrtcTransport(const std::string& stream_id)
    : connection_established_(false), stream_id_{stream_id}, use_shared_socket_(false) {
  int cfg_timeout = ServerConfig::GetInstance().GetKeyframeTimeoutMs();
  int cfg_cooldown = ServerConfig::GetInstance().GetPliCooldownMs();
  keyframe_timeout_ms_ = (cfg_timeout > 0) ? cfg_timeout : 2000;
  pli_cooldown_ms_ = (cfg_cooldown > 0) ? cfg_cooldown : 1000;
}

void WebrtcTransport::OnMediaPacketGenerated(MediaPacket::Pointer packet) {
  std::unique_lock<std::mutex> lock(latch_mutex_);
  latch_cv_.wait(lock, [this] { return latch_count_ == 0; });
  if (connection_established_) {
    if (packet->PacketType() == MediaPacket::Type::kVideo) {
      static int video_count = 0;
      video_count++;
      // 如果是拉流端（没有 rtp_receiver_observer_ 和 webrtc_media_source_），前几个包打印详细日志
      if (!rtp_receiver_observer_ && !webrtc_media_source_) {
        if (video_count == 1 || video_count <= 10) {
          spdlog::info("[W2R_RELAY] WebrtcTransport: Sending video packet #{} to browser (streamId: {}, size: {}, is_key: {})", 
                       video_count, stream_id_, packet->Size(), packet->IsKey());
        } else if (video_count % 100 == 0) {
          spdlog::info("[W2R_RELAY] WebrtcTransport: Sent {} video packets to browser (streamId: {})", 
                       video_count, stream_id_);
        }
      } else if (video_count % kLogVideoPacketInterval == 0) {
        spdlog::debug("WebrtcTransport: received {} video packets, connection established", video_count);
      }
      message_loop_.post(
          std::bind(&WebrtcTransport::OnIncomingH264Packet, this, packet));
    } else {
      static int audio_count = 0;
      audio_count++;
      // 如果是拉流端，前几个包打印详细日志
      if (!rtp_receiver_observer_ && !webrtc_media_source_) {
        if (audio_count == 1 || audio_count <= 10) {
          spdlog::info("[W2R_RELAY] WebrtcTransport: Sending audio packet #{} to browser (streamId: {}, size: {})", 
                       audio_count, stream_id_, packet->Size());
        } else if (audio_count % 1000 == 0) {
          spdlog::info("[W2R_RELAY] WebrtcTransport: Sent {} audio packets to browser (streamId: {})", 
                       audio_count, stream_id_);
        }
      } else if (audio_count % kLogAudioPacketInterval == 0) {
        spdlog::debug("WebrtcTransport: received {} audio packets, connection established", audio_count);
      }
      message_loop_.post(
          std::bind(&WebrtcTransport::OnIncomingOpusPacket, this, packet));
    }
  } else {
    static uint32_t dropped_count = 0;
    dropped_count++;
    if (dropped_count == 1 || dropped_count % 100 == 0) {
      spdlog::warn("[W2R_RELAY] WebrtcTransport: Connection not established, dropping media packet #{} (streamId: {}, waiting for DTLS handshake...)", 
                   dropped_count, stream_id_);
    }
  }
}

void WebrtcTransport::OnMediaSouceEnd() {
  // 通知 WebRTC 媒体源结束（用于 webrtc2webrtc）
  if (webrtc_media_source_) {
    webrtc_media_source_->OnMediaSourceEnd();
  }
  Shutdown();
}

// 实现 WebrtcMediaSource::Observer 接口（拼写正确的版本）
void WebrtcTransport::OnMediaSourceEnd() {
  // 调用 RtmpPuller::Observer 的实现（统一处理，注意 RtmpPuller 使用拼写错误的 OnMediaSouceEnd）
  OnMediaSouceEnd();
}

void WebrtcTransport::RewriteOutgoingVideoSsrc(uint8_t* buffer, size_t size) {
  if (!buffer || size < 12) {
    return;
  }

  if (local_video_ssrc_ == 0) {
    return;
  }

  uint8_t payload_type = buffer[1] & 0x7F;
  bool is_video_payload = (h264_payload_types_.find(payload_type) != h264_payload_types_.end()) ||
                          (payload_type == rtp_h264_payload_) ||
                          (payload_type == rtp_h264_rtx_payload_);
  if (!is_video_payload) {
    return;
  }

  uint32_t current_ssrc = LoadUInt32BE(buffer + 8);
  if (current_ssrc == local_video_ssrc_) {
    return;
  }

  StoreUInt32BE(buffer + 8, local_video_ssrc_);
  static uint32_t rewrite_log_count = 0;
  rewrite_log_count++;
  if (rewrite_log_count <= 5 || rewrite_log_count % 100 == 0) {
    spdlog::info("[W2R_RELAY] WebrtcTransport: Rewriting outgoing video SSRC from {} to {} (streamId: {}, payload_type: {})",
                 current_ssrc, local_video_ssrc_, stream_id_, payload_type);
  }
}

void WebrtcTransport::OnRtpPacket(const uint8_t* data, size_t size) {
  // webrtc2webrtc 中继模式：拉流端接收原始 RTP 包，通过自身线程发送
  if (!data || size == 0) {
    return;
  }

  // 检查连接是否已建立
  if (!connection_established_ || !dtls_ready_) {
    static uint32_t not_ready_count = 0;
    if (++not_ready_count == 1 || not_ready_count % 100 == 0) {
      spdlog::warn("[W2R_RELAY] WebrtcTransport: Cannot send RTP packet, connection not ready (streamId: {})", stream_id_);
    }
    return;
  }

  // 检查 endpoint 是否有效
  if (selected_endpoint_.port() == 0) {
    static uint32_t invalid_endpoint_count = 0;
    if (++invalid_endpoint_count == 1 || invalid_endpoint_count % 100 == 0) {
      spdlog::warn("[W2R_RELAY] WebrtcTransport: Invalid endpoint (port=0), cannot send RTP packet (streamId: {})", stream_id_);
    }
    return;
  }

  if (size > 65536) {
    spdlog::error("[W2R_RELAY] WebrtcTransport: RTP packet too large: {} bytes (streamId: {})", size, stream_id_);
    return;
  }

  // 将数据拷贝到独立缓冲区，并将发送逻辑切换到 transport 自己的线程
  auto packet = std::make_shared<std::vector<uint8_t>>(size);
  memcpy(packet->data(), data, size);

  auto self = shared_from_this();
  message_loop_.post([self, packet]() {
    self->ProcessDirectRtpPacket(packet->data(), packet->size());
  });
}

void WebrtcTransport::ProcessDirectRtpPacket(const uint8_t* data, size_t size) {
  if (!data || size == 0) {
    return;
  }

  if (!connection_established_ || !dtls_ready_) {
    return;
  }

  if (selected_endpoint_.port() == 0) {
    return;
  }

  memcpy(protect_buffer_, data, size);
  RewriteOutgoingVideoSsrc(reinterpret_cast<uint8_t*>(protect_buffer_), size);

  int protected_length = 0;
  if (!send_srtp_session_ ||
      !send_srtp_session_->ProtectRtp(protect_buffer_, size, 65536, &protected_length)) {
    static uint32_t protect_fail_count = 0;
    if (++protect_fail_count == 1 || protect_fail_count % 100 == 0) {
      spdlog::error("[W2R_RELAY] WebrtcTransport: Failed to protect RTP packet (streamId: {})", stream_id_);
    }
    return;
  }

  static uint32_t rtp_send_count = 0;
  rtp_send_count++;
  if (rtp_send_count == 1 || rtp_send_count <= 10 || rtp_send_count % 100 == 0) {
    uint8_t* buffer = reinterpret_cast<uint8_t*>(protect_buffer_);
    uint8_t payload_type = buffer[1] & 0x7F;
    uint16_t seq_num = LoadUInt16BE(buffer + 2);
    uint32_t timestamp = LoadUInt32BE(buffer + 4);
    uint32_t ssrc = LoadUInt32BE(buffer + 8);
    spdlog::info("[W2R_RELAY] WebrtcTransport: Sending RTP packet #{} to browser (streamId: {}, endpoint: {}:{}, size: {}, payload_type: {}, seq: {}, timestamp: {}, ssrc: {})",
                 rtp_send_count, stream_id_, selected_endpoint_.address().to_string(), selected_endpoint_.port(),
                 protected_length, payload_type, seq_num, timestamp, ssrc);
  }

  if (use_shared_socket_) {
    SharedUdpSocket::GetInstance().SendData(reinterpret_cast<uint8_t*>(protect_buffer_), protected_length, selected_endpoint_);
  } else if (udp_socket_) {
    udp_socket_->SendData(reinterpret_cast<uint8_t*>(protect_buffer_), protected_length, &selected_endpoint_);
  } else {
    static uint32_t no_socket_count = 0;
    if (++no_socket_count == 1 || no_socket_count % 100 == 0) {
      spdlog::warn("[W2R_RELAY] WebrtcTransport: No socket available, cannot send RTP packet (streamId: {})", stream_id_);
    }
    return;
  }

  rtp_packet_count_++;
}

bool WebrtcTransport::Start() {
  uint16_t webrtc_port = ServerConfig::GetInstance().GetWebRtcPort();
  
  // 根据配置选择使用共享 socket 或独立 socket
  if (webrtc_port > 0) {
    // 固定端口模式：使用共享 socket
    use_shared_socket_ = true;
    auto& shared_socket = SharedUdpSocket::GetInstance();
    if (!shared_socket.GetListeningPort()) {
      // 如果共享 socket 未初始化，先初始化
      if (!shared_socket.Initialize(ServerConfig::GetInstance().GetIp(), webrtc_port)) {
        spdlog::error("Failed to initialize SharedUdpSocket.");
        return false;
      }
    }
    spdlog::debug("WebrtcTransport: using shared socket on port {}", webrtc_port);
  } else {
    // 范围分配模式：使用独立 socket
    use_shared_socket_ = false;
    udp_socket_.reset(new UdpSocket(message_loop_, this, 5000));
    udp_socket_->SetMinMaxPort(ServerConfig::GetInstance().GetWebRtcMinPort()
      , ServerConfig::GetInstance().GetWebRtcMaxPort());
    if (!udp_socket_->Listen(ServerConfig::GetInstance().GetIp()))
      return false;
    spdlog::debug("WebrtcTransport: using independent socket on port {}", udp_socket_->GetListeningPort());
  }
  
  ice_lite_.reset(new IceLite(ice_ufrag_, this));
  send_srtp_session_.reset(new SrtpSession());
  recv_srtp_session_.reset(new SrtpSession());
  dtls_transport_.reset(new DtlsTransport(message_loop_, this));
  dtls_transport_->SetRemoteFingerprint(fingerprint_type_,
                                        fingerprint_hash_.c_str());
  if (!dtls_transport_->Init())
    return false;
  
  // 如果是共享 socket 模式，注册为等待中的客户端
  // 这样第一个 STUN 消息可以被路由到这里，然后自动注册实际的 endpoint
  if (use_shared_socket_) {
    SharedUdpSocket::GetInstance().RegisterPendingClient(this);
  }
  
  // 初始化 Jitter Buffer（用于 RTP 包排序）
  jitter_buffer_.reset(new JitterBuffer(this));
  jitter_buffer_timer_.reset(new Timer(message_loop_, this));
  jitter_buffer_timer_->AsyncWait(100);  // 每 100ms 检查一次
  
  // 初始化 RTP 解包器（用于接收端模式）
  depacketizer_observer_.reset(new RtpDepacketizerObserver(this));
  h264_depacketizer_.reset(new H264RtpDepacketizer(90000, depacketizer_observer_.get(), message_loop_));
  // 只在有 Opus payload type 时才初始化 Opus 解包器
  if (rtp_opus_payload_ != -1) {
    opus_depacketizer_.reset(new OpusRtpDepacketizer(48000, depacketizer_observer_.get()));
  }
  
  // 创建 work_guard 防止 message_loop_.run() 立即退出
  // 在共享 socket 模式下，message_loop 没有 async 操作，需要 work_guard 保持活跃
  work_guard_.reset(new asio::executor_work_guard<asio::io_context::executor_type>(
      message_loop_.get_executor()));

  if (work_thread_.get_id() == std::thread::id())
    work_thread_ = std::thread([this] { message_loop_.run(); });
  return true;
}

WebrtcTransport::~WebrtcTransport() {
  // 注销 RTMP Puller 观察者（用于 rtmp2webrtc）
  auto media_source = RtmpManager::GetInstance().QueryPuller(stream_id_);
  if (media_source)
    media_source->DeregisterObserver(this);
  
  // 注销 WebRTC MediaSource RTP 观察者（用于 webrtc2webrtc 观看端）
  // 注意：正常情况下，Shutdown()/Stop() 已经调用了 DetachFromMediaSource()，
  // 这里作为兜底，防止异常路径下未调用 Shutdown() 的情况
  if (webrtc_media_source_as_rtp_observer_) {
    webrtc_media_source_as_rtp_observer_->DeregisterRtpObserver(this);
    webrtc_media_source_as_rtp_observer_ = nullptr;
    spdlog::warn("[W2R_RELAY] WebrtcTransport: RTP observer not detached before destructor, deregistered as fallback (streamId: {})", stream_id_);
  }
  
  spdlog::debug("Call WebrtcTransport's destructor.");
}

void WebrtcTransport::Stop() {
  // 提前注销 RTP 观察者，避免媒体源线程在停止过程中访问已销毁的对象
  // 注意：DetachFromMediaSource() 内部会检查指针，非 webrtc2webrtc 模式不会执行任何操作
  DetachFromMediaSource();
  
  // 释放 work_guard，允许 message_loop 退出
  work_guard_.reset();
  message_loop_.stop();
  
  // 如果是共享 socket 模式，注销客户端
  if (use_shared_socket_) {
    if (selected_endpoint_.port() > 0) {
      SharedUdpSocket::GetInstance().UnregisterClient(selected_endpoint_);
    } else {
      // 如果还没有注册endpoint，从等待列表中移除
      SharedUdpSocket::GetInstance().UnregisterPendingClient(this);
    }
  } else {
    if (udp_socket_)
      udp_socket_->Close();
  }
  
  if (dtls_transport_)
    dtls_transport_->Stop();
  if (media_stream_)
    media_stream_->Stop();

  if (work_thread_.joinable())
    work_thread_.join();
}

bool WebrtcTransport::SetOffer(const std::string& offer) {
  auto session = sdptransform::parse(offer);
  if (session.find("media") == session.end()) {
    spdlog::error("WebrtcTransport: No media in offer SDP");
    return false;
  }

  auto media = session.at("media");
  rtp_h264_payload_ = -1;
  rtp_h264_rtx_payload_ = -1;
  rtp_opus_payload_ = -1;
  h264_payload_types_.clear();  // 清空 H.264 payload types 集合

  for (int i = 0; i < media.size(); ++i) {
    if (media[i].find("setup") == media[i].end()) {
      spdlog::error("There are no 'setup' in m-line of SDP.");
      return false;
    }

    remote_setup_ = media[i].at("setup");

    if (media[i].find("iceUfrag") == media[i].end() ||
        media[i].find("icePwd") == media[i].end()) {
      spdlog::error("There are no 'iceUfrag' and 'icePwd' in m-line of SDP.");
      return false;
    }

    if (ice_ufrag_.empty() || ice_pwd_.empty()) {
      ice_ufrag_ = media[i].at("iceUfrag");
      ice_pwd_ = media[i].at("icePwd");
    }

    if (media[i].find("fingerprint") == media[i].end()) {
      spdlog::error("There are no 'fingerprint' in m-line of SDP.");
      return false;
    }

    auto fingerprint = media[i].at("fingerprint");

    if (fingerprint.find("type") == fingerprint.end() ||
      fingerprint.find("hash") == fingerprint.end())
      return false;

    if (fingerprint_type_.empty() || fingerprint_hash_.empty()) {
      fingerprint_type_ = fingerprint.at("type");
      fingerprint_hash_ = fingerprint.at("hash");
    }

    if (media[i].at("type") == "audio") {
      auto& audio = media[i];
      if (audio.find("rtp") == audio.end())
        return false;
      auto& audio_rtp = audio.at("rtp");
      for (auto& rtp_item : audio_rtp) {
        if (rtp_item.at("codec") == "opus") {
          rtp_opus_payload_ = rtp_item.at("payload");
          spdlog::info("[W2R_DEBUG] WebrtcTransport::SetOffer: Found Opus payload type: {}", rtp_opus_payload_);
        }
      }
    }

    if (media[i].at("type") == "video") {
      auto& video = media[i];
      if (video.find("rtp") == video.end())
        return false;
      auto& video_rtp = video.at("rtp");
      // ============================================================
      // 【关键修复】H.264 Payload Type 选择策略
      // ============================================================
      // 问题：浏览器在 offer 中提供多个 H.264 payload types（103, 107, 109, 115, 117, 39 等），
      //      服务器遍历时会覆盖，最终可能选择最后一个，而浏览器实际选择了另一个。
      // 解决：选择第一个 H.264 payload type（通常是最优先的），确保与浏览器实际使用的匹配。
      // 参考文档：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 2
      // ============================================================
      // 记录所有编码格式，用于调试
      std::vector<std::pair<std::string, int>> all_codecs;
      for (auto& rtp_item : video_rtp) {
        std::string codec_name = rtp_item.at("codec");
        int payload = rtp_item.at("payload");
        all_codecs.push_back({codec_name, payload});
        
        // 【临时方案】接受所有 H.264 payload types，因为浏览器可能无视 Offer SDP 中的配置
        // 问题：浏览器会无视修改后的 SDP，坚持使用自己选择的 payload type
        // 解决：服务器接受所有 H.264 payload types，兼容不同的 packetization-mode
        if (rtp_item.at("codec") == "H264") {
          h264_payload_types_.insert(payload);  // 添加所有 H.264 payload types
          // 选择第一个作为 Answer SDP 中的 payload type
          if (rtp_h264_payload_ == -1) {
            rtp_h264_payload_ = payload;
            spdlog::info("[W2R_DEBUG] WebrtcTransport::SetOffer: Selected H264 payload type for Answer: {}", rtp_h264_payload_);
          }
        }
      }
      // 编码格式详细信息改为 debug
      spdlog::debug("WebrtcTransport: Selected H264 payload type: {}", rtp_h264_payload_);

      // 【问题 5】RTX payload type 识别
      // 问题：代码只识别了一个 RTX payload type，但实际上可能有多个（每个 H.264 payload type 可能有一个对应的 RTX）
      // 当前实现：只识别与第一个 H.264 payload type 对应的 RTX
      // 待改进：收集所有 RTX payload types，支持多个 RTX payload types
      // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 5
      if (video.find("fmtp") != video.end()) {
        auto& fmtp = video.at("fmtp");
        std::string h264_rtx_config =
            "apt=" + std::to_string(rtp_h264_payload_);
        for (auto& fmtp_item : fmtp) {
          if (fmtp_item.at("config") == h264_rtx_config) {
            rtp_h264_rtx_payload_ = fmtp_item.at("payload");
          }
        }
      }
      
      // 从 offer SDP 中提取浏览器的视频 SSRC（用于发送 PLI 请求关键帧）
      // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 1
      if (video.find("ssrcs") != video.end()) {
        auto& ssrcs = video.at("ssrcs");
        for (auto& ssrc_item : ssrcs) {
          if (ssrc_item.find("id") != ssrc_item.end()) {
            uint32_t ssrc_id = ssrc_item.at("id");
            // 查找第一个非 RTX 的 SSRC（RTX SSRC 通常在 ssrc-group 中）
            if (remote_video_ssrc_ == 0) {
              remote_video_ssrc_ = ssrc_id;
            }
          }
        }
      }
      
      // 如果从 ssrcs 中没有找到，尝试从 ssrc-groups 中获取
      if (remote_video_ssrc_ == 0 && video.find("ssrcGroups") != video.end()) {
        auto& ssrc_groups = video.at("ssrcGroups");
        for (auto& group : ssrc_groups) {
          if (group.find("ssrcs") != group.end()) {
            std::string ssrcs_str = group.at("ssrcs");
            // 解析 SSRC 列表（通常是 "ssrc1 ssrc2" 格式，第一个是主 SSRC）
            size_t space_pos = ssrcs_str.find(' ');
            if (space_pos != std::string::npos) {
              std::string first_ssrc = ssrcs_str.substr(0, space_pos);
              try {
                remote_video_ssrc_ = std::stoul(first_ssrc);
              } catch (...) {
                // 忽略解析错误
              }
            }
          }
        }
      }
    }
  }

  // H264 是必需的，Opus 和 H264 RTX 是可选的（屏幕共享可能只有视频）
  if (rtp_h264_payload_ == -1) {
    spdlog::error("WebrtcTransport: Missing required H264 payload type");
    return false;
  }
  
  spdlog::info("WebrtcTransport: SDP parsed, H264: {}, Opus: {}, RTX: {}", 
               rtp_h264_payload_, rtp_opus_payload_, rtp_h264_rtx_payload_);
  return true;
}

std::string WebrtcTransport::CreateAnswer() {
  // ============================================================
  // 【关键修复】SDP Direction 动态设置
  // ============================================================
  // 问题：服务器在 publisher 场景中错误地将 direction 设置为 sendonly，
  //      导致浏览器编码器没有激活，无法发送 RTP 包。
  // 解决：根据场景动态设置 direction：
  //      - 如果有 rtp_receiver_observer_：publisher 场景（WebRTC → RTMP），
  //        服务器接收，direction = recvonly（让浏览器发送）
  //      - 如果有 webrtc_media_source_：publisher 场景（WebRTC → WebRTC 推流端），
  //        服务器接收，direction = recvonly（让浏览器发送）
  //      - 如果都没有：viewer 场景（RTMP → WebRTC），
  //        服务器发送，direction = sendonly（让浏览器接收）
  // 参考文档：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 1
  // ============================================================
  bool is_publisher = (rtp_receiver_observer_ != nullptr) || (webrtc_media_source_ != nullptr);
  std::string video_direction = is_publisher ? "recvonly" : "sendonly";
  std::string audio_direction = is_publisher ? "recvonly" : "sendonly";
  
  spdlog::debug("WebrtcTransport: Creating answer, publisher: {}, video: {}, audio: {}", 
                is_publisher, video_direction, audio_direction);
  
  // webrtc2webrtc 中继模式：如果设置了强制 SSRC，使用它；否则使用默认值
  const uint32_t video_h264_ssrc = (forced_video_ssrc_ != 0) ? forced_video_ssrc_ : 12345678;
  const uint32_t video_h264_rtx_ssrc = 9527;
  const uint32_t audio_opus_ssrc = 87654321;
  local_video_ssrc_ = video_h264_ssrc;
  
  if (forced_video_ssrc_ != 0) {
    spdlog::info("[W2R_RELAY] WebrtcTransport: Using forced video SSRC {} in Answer SDP (streamId: {})", 
                 video_h264_ssrc, stream_id_);
  }

  nlohmann::json candidate;
  candidate["foundation"] = "4";
  candidate["component"] = 1;
  candidate["transport"] = "udp";
  candidate["priority"] = 2130706431;
  candidate["ip"] = ServerConfig::GetInstance().GetAnnouncedIp();
  // 根据模式获取端口
  if (use_shared_socket_) {
    candidate["port"] = SharedUdpSocket::GetInstance().GetListeningPort();
  } else {
    candidate["port"] = udp_socket_->GetListeningPort();
  }
  candidate["type"] = "host";

  std::string answer;
  try {
    nlohmann::json answe_jsonr;
    answe_jsonr["version"] = "0";
    nlohmann::json origin;
    origin["username"] = "-";
    origin["sessionId"] = 1495799811084970;
    origin["sessionVersion"] = 1495799811084970;
    origin["netType"] = "IN";
    origin["ipVer"] = 4;
    origin["adddress"] = "0.0.0.0";
    answe_jsonr["origin"] = origin;
    nlohmann::json timing;
    timing["start"] = 0;
    timing["stop"] = 0;
    answe_jsonr["timing"] = timing;
    answe_jsonr["iceUfrag"] = ice_lite_->GetLocalUfrag();
    answe_jsonr["icePwd"] = ice_lite_->GetLocalPassword();
    answe_jsonr["icelite"] = "ice-lite";
    answe_jsonr["setup"] = "active";
    nlohmann::json fingerprint;
    fingerprint["type"] = "sha-256";
    fingerprint["hash"] = DtlsContext::GetInstance().GetCertificateFingerPrint(
        DtlsContext::Hash::kSha256);
    answe_jsonr["fingerprint"] = fingerprint;
    nlohmann::json groups;
    groups[0]["type"] = "BUNDLE";
    // 根据是否有音频动态设置 mids
    if (rtp_opus_payload_ != -1) {
      groups[0]["mids"] = "0 1";
    } else {
      groups[0]["mids"] = "0";
    }
    answe_jsonr["groups"] = groups;
    nlohmann::json msidSemantic;
    msidSemantic["semantic"] = "WMS";
    msidSemantic["token"] = "WebrtcStreamServer";
    answe_jsonr["msidSemantic"] = msidSemantic;

    answe_jsonr["media"] = nlohmann::json::array();

    nlohmann::json video_media;
    video_media["type"] = "video";
    video_media["port"] = 9;
    video_media["protocol"] = "UDP/TLS/RTP/SAVPF";
    // 【关键修复】Answer SDP 中只包含 H.264 payload type，强制浏览器使用 H.264
    // 根据是否有 RTX 动态设置 payloads（只包含 H.264，不包含 VP8 等其他编码格式）
    // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 2
    if (rtp_h264_rtx_payload_ != -1) {
      video_media["payloads"] = std::to_string(rtp_h264_payload_) + " " +
                                std::to_string(rtp_h264_rtx_payload_);
    } else {
      video_media["payloads"] = std::to_string(rtp_h264_payload_);
    }
    answe_jsonr["media"][0] = video_media;

    nlohmann::json video_connection;
    video_connection["version"] = 4;
    video_connection["ip"] = "0.0.0.0";
    answe_jsonr["media"][0]["connection"] = video_connection;

    answe_jsonr["media"][0]["mid"] = "0";
    // 【关键修复】根据场景设置 direction：publisher 场景为 recvonly，viewer 场景为 sendonly
    // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 1
    answe_jsonr["media"][0]["direction"] = video_direction;
    answe_jsonr["media"][0]["rtcpMux"] = "rtcp-mux";
    answe_jsonr["media"][0]["msid"] = "WebrtcStreamServer VideoTrackId";

    nlohmann::json rtcpFb;
    rtcpFb[0]["payload"] = rtp_h264_payload_;
    rtcpFb[0]["type"] = "nack";
    answe_jsonr["media"][0]["rtcpFb"] = rtcpFb;

    answe_jsonr["media"][0]["rtp"] = nlohmann::json::array();
    nlohmann::json video_h264_rtp;
    video_h264_rtp["payload"] = rtp_h264_payload_;
    video_h264_rtp["codec"] = "H264";
    video_h264_rtp["rate"] = 90000;
    answe_jsonr["media"][0]["rtp"][0] = video_h264_rtp;

    // 只在有 RTX payload type 时才添加 RTX 配置
    if (rtp_h264_rtx_payload_ != -1) {
      nlohmann::json video_h264_rtx;
      video_h264_rtx["payload"] = rtp_h264_rtx_payload_;
      video_h264_rtx["codec"] = "rtx";
      video_h264_rtx["rate"] = 90000;
      answe_jsonr["media"][0]["rtp"][1] = video_h264_rtx;
      nlohmann::json fmtp;
      fmtp[0]["payload"] = rtp_h264_rtx_payload_;
      fmtp[0]["config"] = "apt=" + std::to_string(rtp_h264_payload_);
      answe_jsonr["media"][0]["fmtp"] = fmtp;
    }

    answe_jsonr["media"][0]["candidates"] = nlohmann::json::array();
    answe_jsonr["media"][0]["candidates"][0] = candidate;

    // 只在有 RTX 时才添加 SSRC groups
    if (rtp_h264_rtx_payload_ != -1) {
      nlohmann::json ssrc_groups;
      ssrc_groups[0]["semantics"] = "FID";
      ssrc_groups[0]["ssrcs"] = std::to_string(video_h264_ssrc) + " " + std::to_string(video_h264_rtx_ssrc);
      answe_jsonr["media"][0]["ssrcGroups"] = ssrc_groups;
    }

    answe_jsonr["media"][0]["ssrcs"] = nlohmann::json::array();
    nlohmann::json cname_ssrc;
    cname_ssrc["id"] = video_h264_ssrc;
    cname_ssrc["attribute"] = "cname";
    cname_ssrc["value"] = "wvod";
    answe_jsonr["media"][0]["ssrcs"].push_back(cname_ssrc);

    nlohmann::json msid_ssrc;
    msid_ssrc["id"] = video_h264_ssrc;
    msid_ssrc["attribute"] = "msid";
    msid_ssrc["value"] = "WebrtcStreamServer VideoTrackId";
    answe_jsonr["media"][0]["ssrcs"].push_back(msid_ssrc);

    nlohmann::json mslabel_ssrc;
    mslabel_ssrc["id"] = video_h264_ssrc;
    mslabel_ssrc["attribute"] = "mslabel";
    mslabel_ssrc["value"] = "WebrtcStreamServer";
    answe_jsonr["media"][0]["ssrcs"].push_back(mslabel_ssrc);

    nlohmann::json label_ssrc;
    label_ssrc["id"] = video_h264_ssrc;
    label_ssrc["attribute"] = "label";
    label_ssrc["value"] = "VideoTrackId";
    answe_jsonr["media"][0]["ssrcs"].push_back(label_ssrc);

    // 只在有 RTX 时才添加 RTX SSRC
    if (rtp_h264_rtx_payload_ != -1) {
      nlohmann::json rtx_cname_ssrc;
      rtx_cname_ssrc["id"] = video_h264_rtx_ssrc;
      rtx_cname_ssrc["attribute"] = "cname";
      rtx_cname_ssrc["value"] = "wvod";
      answe_jsonr["media"][0]["ssrcs"].push_back(rtx_cname_ssrc);

      nlohmann::json rtx_msid_ssrc;
      rtx_msid_ssrc["id"] = video_h264_rtx_ssrc;
      rtx_msid_ssrc["attribute"] = "msid";
      rtx_msid_ssrc["value"] = "WebrtcStreamServer VideoTrackId";
      answe_jsonr["media"][0]["ssrcs"].push_back(rtx_msid_ssrc);

      nlohmann::json rtx_mslabel_ssrc;
      rtx_mslabel_ssrc["id"] = video_h264_rtx_ssrc;
      rtx_mslabel_ssrc["attribute"] = "mslabel";
      rtx_mslabel_ssrc["value"] = "WebrtcStreamServer";
      answe_jsonr["media"][0]["ssrcs"].push_back(rtx_mslabel_ssrc);

      nlohmann::json rtx_label_ssrc;
      rtx_label_ssrc["id"] = video_h264_rtx_ssrc;
      rtx_label_ssrc["attribute"] = "label";
      rtx_label_ssrc["value"] = "VideoTrackId";
      answe_jsonr["media"][0]["ssrcs"].push_back(rtx_label_ssrc);
    }

    // 只在有 Opus payload type 时才添加音频媒体
    if (rtp_opus_payload_ != -1) {
      nlohmann::json audio_media;
      audio_media["type"] = "audio";
      audio_media["port"] = 9;
      audio_media["protocol"] = "UDP/TLS/RTP/SAVPF";
      audio_media["payloads"] = std::to_string(rtp_opus_payload_);
      answe_jsonr["media"][1] = audio_media;

      nlohmann::json audio_connection;
      audio_connection["version"] = 4;
      audio_connection["ip"] = "0.0.0.0";
      answe_jsonr["media"][1]["connection"] = audio_connection;

      answe_jsonr["media"][1]["mid"] = "1";
      // 根据场景设置 direction：publisher 场景为 recvonly，viewer 场景为 sendonly
      answe_jsonr["media"][1]["direction"] = audio_direction;
      answe_jsonr["media"][1]["rtcpMux"] = "rtcp-mux";
      answe_jsonr["media"][1]["msid"] = "WebrtcStreamServer AudioTrackId";

      answe_jsonr["media"][1]["rtp"] = nlohmann::json::array();
      nlohmann::json audio_opus_rtp;
      audio_opus_rtp["payload"] = rtp_opus_payload_;
      audio_opus_rtp["codec"] = "opus";
      audio_opus_rtp["rate"] = 48000;
      audio_opus_rtp["encoding"] = "2";
      answe_jsonr["media"][1]["rtp"][0] = audio_opus_rtp;

      nlohmann::json fmtp;
      fmtp[0]["payload"] = rtp_opus_payload_;
      fmtp[0]["config"] = "minptime=20;useinbandfec=1";
      answe_jsonr["media"][1]["fmtp"] = fmtp;

      answe_jsonr["media"][1]["candidates"] = nlohmann::json::array();
      answe_jsonr["media"][1]["candidates"][0] = candidate;

      answe_jsonr["media"][1]["ssrcs"] = nlohmann::json::array();
      nlohmann::json cname_ssrc;
      cname_ssrc["id"] = audio_opus_ssrc;
      cname_ssrc["attribute"] = "cname";
      cname_ssrc["value"] = "wvod";
      answe_jsonr["media"][1]["ssrcs"].push_back(cname_ssrc);

      nlohmann::json msid_ssrc;
      msid_ssrc["id"] = audio_opus_ssrc;
      msid_ssrc["attribute"] = "msid";
      msid_ssrc["value"] = "WebrtcStreamServer AudioTrackId";
      answe_jsonr["media"][1]["ssrcs"].push_back(msid_ssrc);

      nlohmann::json mslabel_ssrc;
      mslabel_ssrc["id"] = audio_opus_ssrc;
      mslabel_ssrc["attribute"] = "mslabel";
      mslabel_ssrc["value"] = "WebrtcStreamServer";
      answe_jsonr["media"][1]["ssrcs"].push_back(mslabel_ssrc);

      nlohmann::json label_ssrc;
      label_ssrc["id"] = audio_opus_ssrc;
      label_ssrc["attribute"] = "label";
      label_ssrc["value"] = "AudioTrackId";
      answe_jsonr["media"][1]["ssrcs"].push_back(label_ssrc);
    }  // if (rtp_opus_payload_ != -1)

    answer = sdptransform::write(answe_jsonr);
  } catch (std::exception& e) {
    spdlog::error("{}", e.what());
  }

  media_stream_ = std::make_unique<MediaStream>(message_loop_, this);
  StreamTrack::RtpParams video_rtp_params;
  video_rtp_params.ssrc = video_h264_ssrc;
  video_rtp_params.clock_rate = 90000;
  video_rtp_params.payload_type = rtp_h264_payload_;
  // 只在有 RTX payload type 时才启用 RTX
  if (rtp_h264_rtx_payload_ != -1) {
    video_rtp_params.rtx_ssrc = video_h264_rtx_ssrc;
    video_rtp_params.rtx_payload_type = rtp_h264_rtx_payload_;
    video_rtp_params.is_rtx_enabled = true;
  } else {
    video_rtp_params.is_rtx_enabled = false;
  }
  video_rtp_params.is_nack_enable_ = true;
  video_rtp_params.media_type = StreamTrack::RtpParams::MediaType::kVideo;
  media_stream_->AddStreamTrack(video_rtp_params);
  
  // 只在有 Opus payload type 时才添加音频流轨道
  if (rtp_opus_payload_ != -1) {
    StreamTrack::RtpParams audio_rtp_params;
    audio_rtp_params.ssrc = audio_opus_ssrc;
    audio_rtp_params.clock_rate = 48000;
    audio_rtp_params.payload_type = rtp_opus_payload_;
    audio_rtp_params.is_nack_enable_ = true;
    audio_rtp_params.media_type = StreamTrack::RtpParams::MediaType::kAudio;
    media_stream_->AddStreamTrack(audio_rtp_params);
  }
  
  return answer;
}

void WebrtcTransport::WritePacket(char* buf, int len) {
  if (use_shared_socket_) {
    SharedUdpSocket::GetInstance().SendData(reinterpret_cast<uint8_t*>(buf), len, selected_endpoint_);
  } else if (udp_socket_) {
    udp_socket_->SendData(reinterpret_cast<uint8_t*>(buf), len, &selected_endpoint_);
  }
}

void WebrtcTransport::OnRtcpPacketSend(uint8_t* data, int size) {
  memcpy(protect_buffer_, data, size);
  int length = 0;
  send_srtp_session_->ProtectRtcp(protect_buffer_, size, 65536, &length);

  if (use_shared_socket_) {
    SharedUdpSocket::GetInstance().SendData(reinterpret_cast<uint8_t*>(protect_buffer_), length, selected_endpoint_);
  } else if (udp_socket_) {
    udp_socket_->SendData(reinterpret_cast<uint8_t*>(protect_buffer_), length, &selected_endpoint_);
  }
}

void WebrtcTransport::OnRtpPacketSend(uint8_t* data, int size) {
  static int rtp_count = 0;
  rtp_count++;
  
  // 如果是拉流端（webrtc2webrtc），前几个包打印详细日志
  bool is_viewer = (!rtp_receiver_observer_ && !webrtc_media_source_);
  if (is_viewer && (rtp_count == 1 || rtp_count <= 10)) {
    // 提取 RTP 头部信息
    uint8_t payload_type = data[1] & 0x7F;
    uint16_t seq_num = LoadUInt16BE(data + 2);
    uint32_t timestamp = LoadUInt32BE(data + 4);
    uint32_t ssrc = LoadUInt32BE(data + 8);
    spdlog::info("[W2R_RELAY] WebrtcTransport: Sending RTP packet #{} to browser (streamId: {}, endpoint: {}:{}, size: {}, payload_type: {}, seq: {}, timestamp: {}, ssrc: {})", 
                 rtp_count, stream_id_, selected_endpoint_.address().to_string(), selected_endpoint_.port(),
                 size, payload_type, seq_num, timestamp, ssrc);
  } else if (rtp_count % kLogRtpPacketInterval == 0) {
    spdlog::debug("WebrtcTransport: sent {} RTP packets to {}", 
                  rtp_count, selected_endpoint_.address().to_string());
  }
  
  // 更新 RTP 包计数器
  rtp_packet_count_++;
  
  // 延迟统计：计算从 MediaPacket 接收到 RTP 发送的延迟
  int64_t send_time = TimeMillis();
  {
    std::lock_guard<std::mutex> lock(packet_timestamps_mutex_);
    if (last_media_packet_receive_time_ > 0) {
      int64_t delay = send_time - last_media_packet_receive_time_;
      if (delay > 0 && delay < 10000) {  // 合理的延迟范围：0-10秒
        total_delay_ms_ += delay;
        delay_sample_count_++;
      }
    }
  }
  
  // 检查 endpoint 是否有效
  if (selected_endpoint_.port() == 0) {
    static uint32_t invalid_endpoint_count = 0;
    invalid_endpoint_count++;
    if (invalid_endpoint_count == 1 || invalid_endpoint_count % 100 == 0) {
      spdlog::warn("[W2R_RELAY] WebrtcTransport: Invalid endpoint (port=0), cannot send RTP packet #{} (streamId: {})", 
                   rtp_count, stream_id_);
    }
    return;
  }
  
  memcpy(protect_buffer_, data, size);
  int length = 0;
  if (!send_srtp_session_->ProtectRtp(protect_buffer_, size, 65536, &length)) {
    static uint32_t protect_fail_count = 0;
    protect_fail_count++;
    if (protect_fail_count == 1 || protect_fail_count % 100 == 0) {
      spdlog::error("[W2R_RELAY] WebrtcTransport: Failed to protect RTP packet #{} (streamId: {})", 
                    rtp_count, stream_id_);
    }
    return;
  }

  if (use_shared_socket_) {
    SharedUdpSocket::GetInstance().SendData(reinterpret_cast<uint8_t*>(protect_buffer_), length, selected_endpoint_);
  } else if (udp_socket_) {
    udp_socket_->SendData(reinterpret_cast<uint8_t*>(protect_buffer_), length, &selected_endpoint_);
  } else {
    static uint32_t no_socket_count = 0;
    no_socket_count++;
    if (no_socket_count == 1 || no_socket_count % 100 == 0) {
      spdlog::warn("[W2R_RELAY] WebrtcTransport: No socket available, cannot send RTP packet #{} (streamId: {})", 
                   rtp_count, stream_id_);
    }
  }
}

void WebrtcTransport::OnIncomingH264Packet(MediaPacket::Pointer packet) {
  // 记录包接收时间戳，用于延迟统计
  // 注意：一个 MediaPacket 可能生成多个 RTP 包，使用最近的时间戳
  int64_t receive_time = TimeMillis();
  {
    std::lock_guard<std::mutex> lock(packet_timestamps_mutex_);
    last_media_packet_receive_time_ = receive_time;
  }
  
  media_stream_->ReceiveH264Packet(packet);
}

void WebrtcTransport::OnIncomingOpusPacket(MediaPacket::Pointer packet) {
  // 记录包接收时间戳，用于延迟统计
  int64_t receive_time = TimeMillis();
  {
    std::lock_guard<std::mutex> lock(packet_timestamps_mutex_);
    last_media_packet_receive_time_ = receive_time;
  }
  
  media_stream_->ReceiveOpusPacket(packet);
}

void WebrtcTransport::RegisterRtpReceiverObserver(RtpReceiverObserver* observer) {
  rtp_receiver_observer_ = observer;
}

void WebrtcTransport::SetMediaSource(WebrtcMediaSource* media_source) {
  webrtc_media_source_ = media_source;
  spdlog::info("WebrtcTransport: Media source set for stream: {}", stream_id_);
}

void WebrtcTransport::SetMediaSourceAsRtpObserver(WebrtcMediaSource* media_source) {
  webrtc_media_source_as_rtp_observer_ = media_source;
  spdlog::info("[W2R_RELAY] WebrtcTransport: Media source as RTP observer set for stream: {}", stream_id_);
}

void WebrtcTransport::SetForcedVideoSsrc(uint32_t ssrc) {
  forced_video_ssrc_ = ssrc;
  if (ssrc != 0) {
    spdlog::info("[W2R_RELAY] WebrtcTransport: Forced video SSRC set to {} (streamId: {})", ssrc, stream_id_);
  }
}

bool WebrtcTransport::RequestVideoKeyFrame(const std::string& reason) {
  if (SendPictureLossIndication()) {
    const int64_t now_ms = TimeMillis();
    last_pli_request_time_ms_ = now_ms;
    awaiting_keyframe_ = true;
    spdlog::info("[W2R_RELAY] WebrtcTransport: Requested keyframe via PLI (streamId: {}, reason: {})",
                 stream_id_, reason);
    return true;
  }

  spdlog::warn("[W2R_RELAY] WebrtcTransport: Failed to send PLI for keyframe request (streamId: {}, reason: {})",
               stream_id_, reason);
  return false;
}

void WebrtcTransport::OnRtpDepacketized(MediaPacket::Pointer packet) {
  if (packet && packet->PacketType() == MediaPacket::Type::kVideo) {
    const int64_t now_ms = TimeMillis();
    if (first_video_packet_time_ms_ == 0) {
      first_video_packet_time_ms_ = now_ms;
    }

    if (packet->IsKey()) {
      if (awaiting_keyframe_) {
        int64_t wait_time = last_pli_request_time_ms_ > 0 ? now_ms - last_pli_request_time_ms_ : 0;
        spdlog::info("WebrtcTransport: Keyframe received after PLI (waited {} ms)", wait_time);
      }

      const uint64_t keyframe_index = ++video_keyframe_count_;
      const int64_t since_last_keyframe = (last_video_keyframe_time_ms_ > 0) ? (now_ms - last_video_keyframe_time_ms_) : 0;
      if (keyframe_index <= 3 || keyframe_index % 30 == 0) {
        spdlog::info("[W2R_RELAY] WebrtcTransport: Video keyframe #{} received (streamId: {}, since_last_keyframe_ms: {}, awaiting_after_pli: {})",
                     keyframe_index, stream_id_, since_last_keyframe, awaiting_keyframe_);
      }

      last_video_keyframe_time_ms_ = now_ms;
      awaiting_keyframe_ = false;
    } else {
      const int64_t reference_time =
          (last_video_keyframe_time_ms_ > 0) ? last_video_keyframe_time_ms_ : first_video_packet_time_ms_;
      if (reference_time > 0) {
        const int64_t gap = now_ms - reference_time;
        if (gap >= keyframe_timeout_ms_) {
          const int64_t pli_gap = last_pli_request_time_ms_ > 0 ? now_ms - last_pli_request_time_ms_ : pli_cooldown_ms_;
          if (pli_gap >= pli_cooldown_ms_) {
            spdlog::warn("WebrtcTransport: No keyframe for {} ms, requesting PLI", gap);
            if (SendPictureLossIndication()) {
              last_pli_request_time_ms_ = now_ms;
              awaiting_keyframe_ = true;
            }
          }
        }
      }
    }
  }

  // 【日志优化】注释掉频繁的解包日志，保留关键错误日志
  // static uint32_t depacketized_count = 0;
  // depacketized_count++;
  // bool is_video = (packet->PacketType() == MediaPacket::Type::kVideo);
  // bool is_key = packet->IsKey();
  // bool should_log = is_key || (depacketized_count % 100 == 0) || (depacketized_count == 1);
  // 
  // if (should_log) {
  //   spdlog::info("[W2R_DEBUG] WebrtcTransport::OnRtpDepacketized: {} packet #{} - size: {}, timestamp: {}, is_key: {}", 
  //                is_video ? "video" : "audio", depacketized_count, packet->Size(), 
  //                packet->TimestampMillis(), is_key);
  // }
  
  static uint32_t depacketized_count = 0;
  depacketized_count++;
  
  // 转发给 RTP 接收观察者（如 RtmpPusher）
  if (rtp_receiver_observer_) {
    rtp_receiver_observer_->OnRtpMediaPacket(packet);
  }
  
  // 转发给 WebRTC 媒体源（用于 webrtc2webrtc 推流端）
  if (webrtc_media_source_) {
    static uint32_t relay_packet_count = 0;
    relay_packet_count++;
    bool is_video = (packet->PacketType() == MediaPacket::Type::kVideo);
    bool is_key = packet->IsKey();
    // 每 100 个包或关键帧打印一次日志
    if (relay_packet_count == 1 || is_key || relay_packet_count % 100 == 0) {
      spdlog::info("[W2R_RELAY] WebrtcTransport: Forwarding {} packet #{} to media source (streamId: {}, size: {}, is_key: {})", 
                   is_video ? "video" : "audio", relay_packet_count, stream_id_, packet->Size(), is_key);
    }
    webrtc_media_source_->OnMediaPacket(packet);
  }
  
  if (!rtp_receiver_observer_ && !webrtc_media_source_) {
    if (depacketized_count == 1) {
      spdlog::warn("[W2R_DEBUG] WebrtcTransport::OnRtpDepacketized: No RTP receiver observer registered");
    }
  }
}

// 发送 RTCP PLI（Payload-Specific Feedback，FMT=1），格式：
//   [V=2|P|FMT=1][PT=206][length][sender_ssrc][media_ssrc]
bool WebrtcTransport::SendPictureLossIndication() {
  if (!dtls_ready_) {
    spdlog::warn("[W2R_DEBUG] WebrtcTransport::SendPictureLossIndication: DTLS not ready, skip PLI");
    return false;
  }
  if (remote_video_ssrc_ == 0 || local_video_ssrc_ == 0) {
    spdlog::warn("[W2R_DEBUG] WebrtcTransport::SendPictureLossIndication: Missing SSRC (local={}, remote={})",
                 local_video_ssrc_, remote_video_ssrc_);
    return false;
  }

  uint8_t buffer[12] = {0};
  ByteWriter writer(buffer, sizeof(buffer));
  bool ok = writer.WriteUInt8(static_cast<uint8_t>((2 << 6) | 1));  // V=2, FMT=1 (PLI)
  ok = ok && writer.WriteUInt8(kRtcpTypePsfb);
  ok = ok && writer.WriteUInt16(2);  // length = (12/4) - 1
  ok = ok && writer.WriteUInt32(local_video_ssrc_);
  ok = ok && writer.WriteUInt32(remote_video_ssrc_);
  if (!ok) {
    spdlog::error("[W2R_DEBUG] WebrtcTransport::SendPictureLossIndication: Failed to serialize PLI packet");
    return false;
  }

  OnRtcpPacketSend(writer.Data(), static_cast<int>(writer.Used()));
  pli_request_count_++;
  spdlog::debug("WebrtcTransport: PLI sent (count: {})", pli_request_count_.load());
  return true;
}

void WebrtcTransport::OnUdpSocketDataReceive(uint8_t* data,
                                      size_t len,
                                      udp::endpoint* remote_ep) {
  // SharedUdpSocket 在独立线程调用此方法
  // 必须将数据复制并 post 到 WebrtcTransport 的 message_loop 线程处理
  // 避免跨线程访问 ice_lite_、dtls_transport_ 等资源
  
  std::vector<uint8_t> data_copy(data, data + len);
  udp::endpoint ep_copy = *remote_ep;
  
  message_loop_.post([this, data_copy = std::move(data_copy), ep_copy]() mutable {
    ProcessUdpDataInOwnThread(data_copy.data(), data_copy.size(), ep_copy);
  });
}

void WebrtcTransport::ProcessUdpDataInOwnThread(uint8_t* data,
                                                size_t len,
                                                const udp::endpoint& remote_ep) {
  // 如果是共享 socket 模式，在收到第一个数据包时注册 endpoint
  if (use_shared_socket_ && selected_endpoint_.port() == 0) {
    selected_endpoint_ = remote_ep;
    SharedUdpSocket::GetInstance().RegisterClient(selected_endpoint_, this);
    spdlog::info("WebrtcTransport: auto-registered endpoint {}:{} from first packet",
                 selected_endpoint_.address().to_string(), selected_endpoint_.port());
  }
  
  // 在 DTLS 就绪后，记录所有接收到的数据包类型（用于调试）
  if (dtls_ready_ && len > 0) {
    bool is_stun = StunMessage::IsStun(data, len);
    bool is_dtls = DtlsContext::IsDtls(data, len);
    bool is_rtcp = RtcpPacket::IsRtcp(data, len);
    bool is_rtp = RtpPacket::IsRtp(data, len);
    
    // 只在不是 STUN 和 DTLS 时记录（STUN 和 DTLS 包太多）
    // 【日志优化】注释掉频繁的接收包日志，保留关键错误日志
    // if (!is_stun && !is_dtls) {
    //   spdlog::info("[W2R_DEBUG] WebrtcTransport: Received {} bytes from {}:{}, is_stun={}, is_dtls={}, is_rtcp={}, is_rtp={}, first_byte=0x{:02x}", 
    //                len, remote_ep.address().to_string(), remote_ep.port(),
    //                is_stun, is_dtls, is_rtcp, is_rtp, data[0]);
    // }
    
    // 如果是推流场景且收到第一个 RTP/RTCP 包，记录
      if ((rtp_receiver_observer_ || webrtc_media_source_) && (is_rtcp || is_rtp)) {
        static bool first_media_packet_logged = false;
        static uint32_t rtp_count = 0;
        static uint32_t rtcp_count = 0;
        if (!first_media_packet_logged) {
          spdlog::info("[W2R_RELAY] WebrtcTransport: First media packet received (streamId: {}, is_rtp: {}, is_rtcp: {}, size: {}, first_byte: 0x{:02x})", 
                       stream_id_, is_rtp, is_rtcp, len, len > 0 ? data[0] : 0);
          first_media_packet_logged = true;
        }
        // 统计前 10 个 RTP/RTCP 包
        if (is_rtp && !is_rtcp) {
          rtp_count++;
          if (rtp_count <= 10) {
            spdlog::info("[W2R_RELAY] WebrtcTransport: RTP packet #{} received (streamId: {}, size: {})", 
                         rtp_count, stream_id_, len);
          }
        } else if (is_rtcp) {
          rtcp_count++;
          if (rtcp_count <= 10) {
            spdlog::info("[W2R_RELAY] WebrtcTransport: RTCP packet #{} received (streamId: {}, size: {})", 
                         rtcp_count, stream_id_, len);
          }
        }
      }
    }
  
  if (StunMessage::IsStun(data, len)) {
    // spdlog::debug("WebrtcTransport: processing STUN message");  // 注释掉，避免日志刷屏
    udp::endpoint ep_mutable = remote_ep;
    ice_lite_->ProcessStunMessage(data, len, &ep_mutable);
  } else if (DtlsContext::IsDtls(data, len)) {
    if (dtls_ready_)
      dtls_transport_->ProcessDataFromPeer(data, len);
    else
      spdlog::warn("Dtls is not ready yet.");
  } else if (RtcpPacket::IsRtcp(data, len)) {
    // RTCP 包：先检查 RTCP（因为 RTCP 的识别更严格，检查 payload type）
    // 【日志优化】注释掉频繁的 RTCP 包日志，保留错误日志
    // spdlog::info("[W2R_DEBUG] WebrtcTransport: Received RTCP packet, size: {}", len);
    int length = 0;
    if (!recv_srtp_session_->UnprotectRtcp(data, len, &length)) {
      spdlog::warn("[W2R_DEBUG] WebrtcTransport: Failed to unprotect the incoming RTCP packet.");
    } else {
      // spdlog::info("[W2R_DEBUG] WebrtcTransport: RTCP packet unprotected successfully, size: {}", length);
    }
    media_stream_->ReceiveRctp(data, length);
  } else if (RtpPacket::IsRtp(data, len) && dtls_ready_) {
    // 先检查是否是 RTCP 包（RTCP 和 RTP 都使用版本号 2，需要先排除 RTCP）
    if (RtcpPacket::IsRtcp(data, len)) {
      // 这是 RTCP 包，不应该进入 RTP 处理分支（已经在上面处理了）
      // 但为了调试，记录一下
      static uint32_t misclassified_count = 0;
      if (++misclassified_count <= 5) {
        spdlog::warn("[W2R_RELAY] WebrtcTransport: RTP check passed but IsRtcp also true (streamId: {}, size: {}, payload_type: 0x{:02x})", 
                     stream_id_, len, len > 1 ? data[1] : 0);
      }
      return;
    }
    
    // RTP 包：确保不是 RTCP 包
    // 处理 RTP 包（接收端模式）
    // 【日志优化】使用采样日志，每 100 个包打印一次，减少日志密度
    static uint32_t rtp_packet_count = 0;
    static uint32_t last_logged_seq = 0;
    rtp_packet_count++;
    
    // 如果是 relay 模式，前几个 RTP 包打印详细日志
    if (webrtc_media_source_) {
      if (rtp_packet_count == 1) {
        uint8_t payload_type = len > 1 ? (data[1] & 0x7F) : 0;
        spdlog::info("[W2R_RELAY] WebrtcTransport: Received first RTP packet (streamId: {}, size: {}, dtls_ready: {}, payload_type: {})", 
                     stream_id_, len, dtls_ready_, payload_type);
      } else if (rtp_packet_count <= 10) {
        uint8_t payload_type = len > 1 ? (data[1] & 0x7F) : 0;
        spdlog::info("[W2R_RELAY] WebrtcTransport: Received RTP packet #{} (streamId: {}, size: {}, payload_type: {})", 
                     rtp_packet_count, stream_id_, len, payload_type);
      }
    }
    
    int length = 0;
    if (recv_srtp_session_->UnprotectRtp(data, len, &length)) {
      // 解析 RTP 头部获取基本信息
      if (length < 12) {
        spdlog::warn("[W2R_DEBUG] WebrtcTransport: RTP packet too small after SRTP unprotect");
        return;
      }

      if (webrtc_media_source_) {
        uint32_t publisher_ssrc = LoadUInt32BE(data + 8);
        webrtc_media_source_->UpdatePublisherVideoSsrc(publisher_ssrc);
      }
      
      // webrtc2webrtc 中继模式：如果有 RTP 观察者，直接转发 RTP 包（不解包）
      if (webrtc_media_source_) {
        // 检查是否有 RTP 观察者（拉流端使用直接转发模式）
        if (webrtc_media_source_->GetRtpObserverCount() > 0) {
          // 直接转发 RTP 包（已 SRTP 解密，未加密）
          static uint32_t direct_forward_count = 0;
          direct_forward_count++;
          if (direct_forward_count == 1 || direct_forward_count <= 10 || direct_forward_count % 100 == 0) {
            uint8_t payload_type = data[1] & 0x7F;
            uint16_t seq_num = LoadUInt16BE(data + 2);
            spdlog::info("[W2R_RELAY] WebrtcTransport: Direct forwarding RTP packet #{} (streamId: {}, seq: {}, payload_type: {}, size: {})", 
                         direct_forward_count, stream_id_, seq_num, payload_type, length);
          }
          webrtc_media_source_->OnRtpPacket(data, length);
          return;  // 直接转发后返回，不再解包
        }
      }
      
      // 从 RTP 头部提取信息（大端序）
      uint8_t payload_type = data[1] & 0x7F;
      uint16_t seq_num = LoadUInt16BE(data + 2);
      uint32_t timestamp = LoadUInt32BE(data + 4);
      uint32_t ssrc = LoadUInt32BE(data + 8);
      
      // 日志已优化：只在首次包或异常情况记录
      if (rtp_packet_count == 1) {
        spdlog::info("WebrtcTransport: First RTP packet received, payload_type: {}, ssrc: {}", 
                     payload_type, ssrc);
      } else if (last_logged_seq > 0 && (seq_num < last_logged_seq || seq_num > last_logged_seq + 200)) {
        // 序列号异常（可能丢包或回绕）
        spdlog::warn("WebrtcTransport: RTP sequence number anomaly, last: {}, current: {}", 
                     last_logged_seq, seq_num);
      }
      last_logged_seq = seq_num;
      
      // 计算 header 大小（固定 12 字节 + 可能的扩展）
      uint8_t cc = data[0] & 0x0F;
      uint32_t header_size = 12 + (cc * 4);
      bool has_extension = (data[0] & 0x10) != 0;
      uint16_t ext_len = 0;
      
      if (has_extension && length >= header_size + 4) {
        ext_len = LoadUInt16BE(data + header_size + 2);
        uint32_t ext_size = 4 + (ext_len * 4);
        
        // 【诊断日志】检查扩展头长度是否合理
        static uint32_t ext_log_count = 0;
        if (++ext_log_count <= 10 || ext_log_count % 1000 == 0) {
          spdlog::info("[W2R_DEBUG] RTP extension header: ext_len={}, ext_size={}, header_size_before={}, total_length={}", 
                       ext_len, ext_size, header_size, length);
        }
        
        // 验证扩展头长度是否合理（不应超过剩余长度）
        if (ext_size > length - header_size) {
          spdlog::error("[W2R_DEBUG] WebrtcTransport: Invalid RTP extension length: ext_len={}, ext_size={}, available={}", 
                       ext_len, ext_size, length - header_size);
          return;
        }
        
        header_size += ext_size;
      }
      
      if (length < header_size) {
        spdlog::warn("WebrtcTransport: RTP packet too small for header (header_size={}, length={}, cc={}, has_ext={}, ext_len={})", 
                     header_size, length, cc, has_extension, ext_len);
        return;
      }
      
      // 【诊断日志】检查 payload 第一个字节（NAL type）
      if (length > header_size) {
        uint8_t first_payload_byte = data[header_size];
        uint8_t nal_type = first_payload_byte & 0x1F;
        
        // RTP payload 详细信息改为 debug，只在可疑情况警告
        bool is_suspicious = nal_type > 9 && nal_type != 24 && nal_type != 28;
        if (is_suspicious) {
          spdlog::warn("WebrtcTransport: Suspicious NAL type: {} (seq: {}, first_byte: 0x{:02x})", 
                       nal_type, seq_num, first_payload_byte);
        } else {
          spdlog::debug("WebrtcTransport: RTP payload - seq: {}, nal_type: {}", seq_num, nal_type);
        }
      }
      
      // 创建 RtpPacket 对象
      RtpPacket rtp_packet(ssrc, seq_num, timestamp, header_size, 
                          const_cast<uint8_t*>(data), length);
      
      // 【关键修复】使用 Jitter Buffer 排序 RTP 包
      // 目的：处理 UDP 传输导致的包乱序问题
      // 参考：cpp_media_server 的 jitterbuffer 实现
      if (jitter_buffer_) {
        if (webrtc_media_source_ && rtp_packet_count <= 5) {
          spdlog::info("[W2R_RELAY] WebrtcTransport: Inputting RTP packet #{} to Jitter Buffer (streamId: {}, seq: {}, payload_type: {})", 
                       rtp_packet_count, stream_id_, seq_num, payload_type);
        }
        jitter_buffer_->InputRtpPacket(&rtp_packet);
      } else {
        // 如果没有 Jitter Buffer，直接解包（向后兼容）
        // 根据 payload_type 选择解包器
        // 【关键修复】支持所有 H.264 payload types（浏览器可能使用不同的 payload type）
        // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 2
        if (h264_payload_types_.find(payload_type) != h264_payload_types_.end() && h264_depacketizer_) {
          // 【关键修复】解包器内部已经通过观察者模式调用了 OnRtpDepacketized，
          // 这里不需要再次调用，避免重复处理
          auto packet = h264_depacketizer_->Depacketize(&rtp_packet);
          // 解包器内部会通过 observer_->OnMediaPacketDepacketized 自动调用 OnRtpDepacketized
          // 这里不需要手动调用，避免重复处理
          (void)packet;  // 避免未使用变量警告
        } else if (payload_type == rtp_opus_payload_ && opus_depacketizer_) {
          spdlog::debug("[W2R_DEBUG] WebrtcTransport: Depacketizing Opus RTP packet");
          auto packet = opus_depacketizer_->Depacketize(&rtp_packet);
          if (packet) {
            spdlog::info("[W2R_DEBUG] WebrtcTransport: Opus depacketized, packet size: {}, timestamp: {}", 
                         (*packet)->Size(), (*packet)->TimestampMillis());
            // 解包成功，通过 OnRtpDepacketized 处理
            OnRtpDepacketized(*packet);
          } else {
            spdlog::debug("[W2R_DEBUG] WebrtcTransport: Opus depacketize returned null");
          }
        } else {
        // 【问题 5】RTX payload type 检查
        // 问题：只检查一个 RTX payload type，但实际上可能有多个
        // 当前实现：只检查 rtp_h264_rtx_payload_（与第一个 H.264 payload type 对应的 RTX）
        // 待改进：检查所有 RTX payload types（需要收集所有 RTX payload types）
        // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 5
        // 注意：payload_type 51 不在 offer SDP 中，可能是浏览器动态生成的另一个 RTX payload type
        bool is_rtx = (payload_type == rtp_h264_rtx_payload_);
        
        // 记录未知的 payload type（排除 RTX，因为 RTX 包不需要解包）
        if (!is_rtx && h264_payload_types_.find(payload_type) == h264_payload_types_.end()) {
          // 构建详细的 payload types 信息用于调试
          std::string h264_pts_str = "none";
          if (!h264_payload_types_.empty()) {
            std::vector<std::string> pts_vec;
            for (const auto& pt : h264_payload_types_) {
              pts_vec.push_back(std::to_string(pt));
            }
            h264_pts_str = "[" + std::string(pts_vec[0]);
            for (size_t i = 1; i < pts_vec.size(); ++i) {
              h264_pts_str += ", " + pts_vec[i];
            }
            h264_pts_str += "]";
          }
          
          // 【问题 5 调试】对于 payload_type 51，检查包内容，确认是否为 RTX 包或包含 H.264 数据
          // RTX 包格式：RTP header + OSN (2 bytes) + Original RTP Packet Payload
          // 如果 payload_type 51 是 RTX 包，payload 前 2 字节是 OSN，后面是原始 RTP 包 payload
          if (payload_type == 51 && length > header_size + 2) {
            // 检查 payload 前几个字节（跳过可能的 OSN），看是否是 H.264 数据
            // H.264 数据特征：NAL unit 起始码 0x00000001 或 FU-A header
            uint8_t* payload_start = data + header_size;
            size_t payload_size = length - header_size;
            
            // 尝试跳过 OSN（2 字节），检查是否是 H.264 数据
            bool might_be_rtx = false;
            bool might_be_h264 = false;
            uint8_t nal_type = 0;
            
            if (payload_size >= 3) {
              // 检查是否是 NAL unit 起始码（0x00000001 或 0x000001）
              if (payload_start[0] == 0x00 && payload_start[1] == 0x00 && 
                  (payload_start[2] == 0x00 || payload_start[2] == 0x01)) {
                might_be_h264 = true;
                if (payload_size >= 5 && payload_start[2] == 0x01) {
                  nal_type = payload_start[3] & 0x1F;
                } else if (payload_size >= 6 && payload_start[2] == 0x00 && payload_start[3] == 0x01) {
                  nal_type = payload_start[4] & 0x1F;
                }
              }
              // 检查是否是 FU-A header（第一个字节是 FU indicator，第二个字节是 FU header）
              else if (payload_size >= 2) {
                uint8_t fu_indicator = payload_start[0];
                uint8_t fu_header = payload_start[1];
                if ((fu_indicator & 0x1F) < 24 && (fu_header & 0xE0) != 0) {
                  might_be_h264 = true;
                  nal_type = fu_header & 0x1F;
                }
              }
              // 【关键修复】检查是否是 Single NAL Unit（第一个字节就是 NAL unit header）
              // Single NAL Unit 格式：第一个字节的低 5 位是 NAL type
              else if (payload_size >= 1) {
                uint8_t first_byte = payload_start[0];
                uint8_t possible_nal_type = first_byte & 0x1F;
                // 检查是否是有效的 NAL type（1-23 是 Single NAL Unit）
                if (possible_nal_type >= 1 && possible_nal_type <= 23) {
                  might_be_h264 = true;
                  nal_type = possible_nal_type;
                }
              }
              
              // 如果直接检查不是 H.264，尝试跳过 OSN（2 字节）再检查
              if (!might_be_h264 && payload_size >= 3) {
                uint8_t* payload_after_osn = payload_start + 2;
                size_t payload_after_osn_size = payload_size - 2;
                if (payload_after_osn_size >= 3 && payload_after_osn[0] == 0x00 && payload_after_osn[1] == 0x00 && 
                    (payload_after_osn[2] == 0x00 || payload_after_osn[2] == 0x01)) {
                  might_be_rtx = true;
                  might_be_h264 = true;
                  if (payload_after_osn_size >= 5 && payload_after_osn[2] == 0x01) {
                    nal_type = payload_after_osn[3] & 0x1F;
                  } else if (payload_after_osn_size >= 6 && payload_after_osn[2] == 0x00 && payload_after_osn[3] == 0x01) {
                    nal_type = payload_after_osn[4] & 0x1F;
                  }
                } else if (payload_after_osn_size >= 2) {
                  uint8_t fu_indicator = payload_after_osn[0];
                  uint8_t fu_header = payload_after_osn[1];
                  if ((fu_indicator & 0x1F) < 24 && (fu_header & 0xE0) != 0) {
                    might_be_rtx = true;
                    might_be_h264 = true;
                    nal_type = fu_header & 0x1F;
                  }
                }
                // 【关键修复】检查跳过 OSN 后是否是 Single NAL Unit
                else if (payload_after_osn_size >= 1) {
                  uint8_t first_byte = payload_after_osn[0];
                  uint8_t possible_nal_type = first_byte & 0x1F;
                  // 检查是否是有效的 NAL type（1-23 是 Single NAL Unit）
                  if (possible_nal_type >= 1 && possible_nal_type <= 23) {
                    might_be_rtx = true;
                    might_be_h264 = true;
                    nal_type = possible_nal_type;
                  }
                }
              }
            }
            
            // 输出调试信息（限制频率，每 100 个包输出一次）
            static uint32_t payload_51_debug_count = 0;
            payload_51_debug_count++;
            if (payload_51_debug_count == 1 || payload_51_debug_count % 100 == 0) {
              std::string preview = "";
              size_t preview_len = std::min(payload_size, size_t(20));
              for (size_t i = 0; i < preview_len; i++) {
                char hex[4];
                snprintf(hex, sizeof(hex), "%02x ", payload_start[i]);
                preview += hex;
              }
              
              spdlog::warn("[W2R_DEBUG] WebrtcTransport: payload_type 51 analysis - size: {}, might_be_rtx: {}, might_be_h264: {}, nal_type: {}, preview: {}", 
                           payload_size, might_be_rtx, might_be_h264, nal_type, preview);
              
              // 如果检测到 SPS/PPS，特别标记
              if (nal_type == 7) {
                spdlog::warn("[W2R_DEBUG] WebrtcTransport: payload_type 51 contains SPS (NAL type 7)!");
              } else if (nal_type == 8) {
                spdlog::warn("[W2R_DEBUG] WebrtcTransport: payload_type 51 contains PPS (NAL type 8)!");
              }
            }
            
            // 【问题 5 修复】如果检测到包含 H.264 数据，尝试解包
            // 即使 payload_type 51 不在 offer SDP 中，如果包含 H.264 数据，也应该解包
            // 【关键修复】在解包前检查 nal_type，如果是 0 则直接拒绝（避免无效数据传递到下游）
            if (might_be_h264 && h264_depacketizer_) {
              // 如果检测到无效的 nal_type 0，直接拒绝，不尝试解包
              if (nal_type == 0) {
                static uint32_t reject_type0_count = 0;
                reject_type0_count++;
                if (reject_type0_count <= 10 || reject_type0_count % 100 == 0) {
                  spdlog::warn("[W2R_DEBUG] WebrtcTransport: Rejecting payload_type 51 with invalid NAL type 0 (count: {})", reject_type0_count);
                }
                // 不尝试解包，直接跳过
              } else {
                // 如果是 RTX 包，需要先解 RTX（跳过 OSN）
                if (might_be_rtx && payload_size >= 2) {
                  // 创建新的 RTP 包，跳过 OSN（前 2 字节）
                  // RTX 包格式：RTP header + OSN (2 bytes) + Original RTP Packet Payload
                  // 我们需要创建一个新的 RTP 包，payload 跳过 OSN
                  uint32_t new_payload_size = payload_size - 2;
                  uint32_t new_total_size = header_size + new_payload_size;
                  
                  // 创建临时缓冲区，复制 RTP header 和 payload（跳过 OSN）
                  std::vector<uint8_t> temp_buffer(new_total_size);
                  memcpy(temp_buffer.data(), data, header_size);  // 复制 RTP header
                  memcpy(temp_buffer.data() + header_size, payload_start + 2, new_payload_size);  // 复制 payload（跳过 OSN）
                  
                  // 创建新的 RtpPacket（使用临时缓冲区）
                  RtpPacket rtx_rtp_packet(ssrc, seq_num, timestamp, header_size,
                                         temp_buffer.data(), new_total_size);
                  
                  // 尝试解包（解包器内部会通过观察者模式自动调用 OnRtpDepacketized）
                  auto packet = h264_depacketizer_->Depacketize(&rtx_rtp_packet);
                  if (packet) {
                    // 从 MediaPacket 中读取真实的 nal_type（用于日志）
                    uint8_t real_nal_type = 0;
                    if ((*packet)->Size() >= 5) {
                      const uint8_t* pkt_data = (*packet)->Data();
                      // 查找起始码后的 NAL type
                      if (pkt_data[0] == 0x00 && pkt_data[1] == 0x00 && 
                          pkt_data[2] == 0x00 && pkt_data[3] == 0x01) {
                        real_nal_type = pkt_data[4] & 0x1F;
                      } else if (pkt_data[0] == 0x00 && pkt_data[1] == 0x00 && 
                                 pkt_data[2] == 0x01) {
                        real_nal_type = pkt_data[3] & 0x1F;
                      }
                    }
                    spdlog::info("[W2R_DEBUG] WebrtcTransport: payload_type 51 (RTX) depacketized successfully, nal_type: {} (from packet)", real_nal_type);
                    // 解包器内部会通过 observer_->OnMediaPacketDepacketized 自动调用 OnRtpDepacketized
                    // 这里不需要手动调用，避免重复处理
                  } else {
                    spdlog::debug("[W2R_DEBUG] WebrtcTransport: payload_type 51 (RTX) depacketize returned null (nal_type: {})", nal_type);
                  }
                } else {
                  // 不是 RTX 包，直接尝试解包（解包器内部会通过观察者模式自动调用 OnRtpDepacketized）
                  auto packet = h264_depacketizer_->Depacketize(&rtp_packet);
                  if (packet) {
                    // 从 MediaPacket 中读取真实的 nal_type（用于日志）
                    uint8_t real_nal_type = 0;
                    if ((*packet)->Size() >= 5) {
                      const uint8_t* pkt_data = (*packet)->Data();
                      // 查找起始码后的 NAL type
                      if (pkt_data[0] == 0x00 && pkt_data[1] == 0x00 && 
                          pkt_data[2] == 0x00 && pkt_data[3] == 0x01) {
                        real_nal_type = pkt_data[4] & 0x1F;
                      } else if (pkt_data[0] == 0x00 && pkt_data[1] == 0x00 && 
                                 pkt_data[2] == 0x01) {
                        real_nal_type = pkt_data[3] & 0x1F;
                      }
                    }
                    spdlog::info("[W2R_DEBUG] WebrtcTransport: payload_type 51 (H.264) depacketized successfully, nal_type: {} (from packet)", real_nal_type);
                    // 解包器内部会通过 observer_->OnMediaPacketDepacketized 自动调用 OnRtpDepacketized
                    // 这里不需要手动调用，避免重复处理
                  } else {
                    spdlog::debug("[W2R_DEBUG] WebrtcTransport: payload_type 51 (H.264) depacketize returned null (nal_type: {})", nal_type);
                  }
                }
              }
            }
          } else {
            spdlog::debug("[W2R_DEBUG] WebrtcTransport: Unknown payload_type: {} (h264 answer: {}, h264 supported: {}, opus: {}, rtx: {})", 
                          payload_type, rtp_h264_payload_, h264_pts_str, 
                          rtp_opus_payload_, rtp_h264_rtx_payload_);
          }
        } else if (is_rtx) {
          // RTX 包不需要解包，浏览器会自动重传原始包
          spdlog::debug("[W2R_DEBUG] WebrtcTransport: Received RTX packet (payload_type: {}), ignoring (RTX packets are handled by browser)", 
                        payload_type);
          }
        }
      }
    } else {
      spdlog::warn("[W2R_DEBUG] WebrtcTransport: Failed to unprotect RTP packet");
    }
  } else {
    spdlog::debug("Received unknown packet type, {} bytes", len);
  }
}

uint64_t WebrtcTransport::GetRtpPacketCount() const {
  return rtp_packet_count_.load();
}

uint64_t WebrtcTransport::GetAverageDelayMs() const {
  uint64_t count = delay_sample_count_.load();
  if (count == 0) {
    return 0;
  }
  return total_delay_ms_.load() / count;
}

void WebrtcTransport::OnUdpSocketError() {
  spdlog::error("Udp socket error.");
  Shutdown();
}

void WebrtcTransport::OnStunMessageSend(uint8_t* data,
                                        size_t size,
                                        udp::endpoint* ep) {
  if (use_shared_socket_) {
    SharedUdpSocket::GetInstance().SendData(data, size, *ep);
  } else if (udp_socket_) {
    udp_socket_->SendData(data, size, ep);
  }
}

void WebrtcTransport::OnIceConnectionCompleted() {
  udp::endpoint new_endpoint = *ice_lite_->GetFavoredCandidate();
  spdlog::info("[W2R_DEBUG] WebrtcTransport::OnIceConnectionCompleted: ICE connection completed, endpoint: {}:{}",
                new_endpoint.address().to_string(), new_endpoint.port());

  // 如果是共享 socket 模式，检查 endpoint 是否需要更新
  if (use_shared_socket_) {
    // 如果 endpoint 改变了（理论上不应该，但为了安全起见）
    if (selected_endpoint_ != new_endpoint) {
      spdlog::info("WebrtcTransport: endpoint changed from {}:{} to {}:{}",
                   selected_endpoint_.address().to_string(), selected_endpoint_.port(),
                   new_endpoint.address().to_string(), new_endpoint.port());
      SharedUdpSocket::GetInstance().UnregisterClient(selected_endpoint_);
      selected_endpoint_ = new_endpoint;
      SharedUdpSocket::GetInstance().RegisterClient(selected_endpoint_, this);
    } else {
      // endpoint 已经注册，不需要更新
      spdlog::debug("WebrtcTransport: endpoint {}:{} already registered",
                    selected_endpoint_.address().to_string(), selected_endpoint_.port());
    }
  } else {
    selected_endpoint_ = new_endpoint;
  }

  spdlog::info("WebrtcTransport: starting DTLS transport with setup: {}", remote_setup_);
  if (!dtls_transport_->Start(remote_setup_)) {
    spdlog::error("DtlsTransport start failed!");
  } else {
    dtls_ready_ = true;
    spdlog::info("WebrtcTransport: DTLS transport started successfully");
  }
}

void WebrtcTransport::OnIceConnectionError() {
  spdlog::error("Ice connection error occurred.");
  Shutdown();
}

void WebrtcTransport::OnDtlsTransportSendData(const uint8_t* data, size_t len) {
  this->WritePacket((char*)data, len);
}

void WebrtcTransport::OnDtlsTransportSetup(SrtpSession::CipherSuite suite,
                                           uint8_t* localMasterKey,
                                           int localMasterKeySize,
                                           uint8_t* remoteMasterKey,
                                           int remoteMasterKeySize) {
  spdlog::info("[W2R_DEBUG] WebrtcTransport::OnDtlsTransportSetup: DTLS ready, cipher suite: {}", 
               static_cast<int>(suite));
  if (!send_srtp_session_->Init(false, suite, localMasterKey,
                                localMasterKeySize))
    spdlog::error("[W2R_DEBUG] WebrtcTransport::OnDtlsTransportSetup: Srtp send session init failed.");
  else
    spdlog::info("[W2R_DEBUG] WebrtcTransport::OnDtlsTransportSetup: SRTP send session initialized");
    
  if (!recv_srtp_session_->Init(true, suite, remoteMasterKey,
                                remoteMasterKeySize))
    spdlog::error("[W2R_DEBUG] WebrtcTransport::OnDtlsTransportSetup: Srtp recv session init failed.");
  else
    spdlog::info("[W2R_DEBUG] WebrtcTransport::OnDtlsTransportSetup: SRTP recv session initialized");
    
  connection_established_ = true;
  {
    std::lock_guard<std::mutex> lock(latch_mutex_);
    latch_count_ = 0;
  }
  latch_cv_.notify_all();
  
  // 根据场景输出不同的日志
  // 同时检查 rtp_receiver_observer_ 和 webrtc_media_source_，判断是否为 publisher 模式
  bool is_publisher = (rtp_receiver_observer_ != nullptr) || (webrtc_media_source_ != nullptr);
  if (is_publisher) {
    spdlog::info("[W2R_DEBUG] WebrtcTransport::OnDtlsTransportSetup: Connection established (publisher mode), " 
                 "ready to receive RTP/RTCP packets from browser. Waiting for browser to send data...");
    spdlog::info("[W2R_DEBUG] WebrtcTransport::OnDtlsTransportSetup: Note - If browser track is muted, " 
                 "it may not send data. Check browser console for track status.");
    // 【可选优化】可以在这里发送 PLI 请求关键帧，主动触发浏览器编码器
    // 注意：PLI 发送需要知道浏览器的视频 SSRC，已在 SetOffer() 中提取
    // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 1
  } else {
    spdlog::info("[W2R_DEBUG] WebrtcTransport::OnDtlsTransportSetup: Connection established (viewer mode), " 
                 "ready to send RTP packets to browser");
    // webrtc2webrtc 中继模式：不使用 GOP 缓存，直接转发
    // 新观察者从连接建立后的下一个包开始接收
    // 检查是否有媒体源，如果有则说明是拉流端
    if (!rtp_receiver_observer_ && !webrtc_media_source_) {
      auto media_source = WebrtcMediaSourceManager::GetInstance().QuerySource(stream_id_);
      if (media_source) {
        spdlog::info("[W2R_RELAY] WebrtcTransport: Viewer connection established, waiting for media packets from media source (streamId: {})", stream_id_);
        spdlog::info("[W2R_RELAY] WebrtcTransport: Media source has {} observers, video packets: {}, audio packets: {}", 
                     media_source->GetObserverCount(), 
                     media_source->GetVideoPacketCount(), 
                     media_source->GetAudioPacketCount());

        if (media_source->RequestKeyFrameFromPublisher("viewer-connection")) {
          spdlog::info("[W2R_RELAY] WebrtcTransport: Initial PLI sent to publisher for viewer (streamId: {})", stream_id_);
        } else {
          spdlog::warn("[W2R_RELAY] WebrtcTransport: Failed to trigger initial keyframe request for viewer (streamId: {})", stream_id_);
        }
      } else {
        spdlog::warn("[W2R_RELAY] WebrtcTransport: Viewer connection established, but media source not found (streamId: {})", stream_id_);
      }
    }
  }
}

void WebrtcTransport::OnDtlsTransportError() {
  spdlog::error("Dtls setup error.");
  Shutdown();
}

void WebrtcTransport::OnDtlsTransportShutdown() {
  spdlog::debug("Dtls is shutdown.");
  Shutdown();
}

void WebrtcTransport::DetachFromMediaSource() {
  // 提前注销 RTP 观察者，避免析构时媒体源线程仍在访问已销毁的对象
  // 注意：此方法只影响 webrtc2webrtc 模式，其他模式（rtmp2webrtc、webrtc2rtmp）
  // 不会设置 webrtc_media_source_as_rtp_observer_，因此不会执行任何操作
  WebrtcMediaSource* media_source = webrtc_media_source_as_rtp_observer_;
  if (media_source) {
    webrtc_media_source_as_rtp_observer_ = nullptr;  // 先清空指针，避免重复调用
    media_source->DeregisterRtpObserver(this);
    spdlog::info("[W2R_RELAY] WebrtcTransport: Detached from media source (streamId: {})", stream_id_);
  }
}

void WebrtcTransport::Shutdown() {
  // 提前注销 RTP 观察者，避免媒体源线程在析构过程中访问已销毁的对象
  // 注意：DetachFromMediaSource() 内部会检查指针，非 webrtc2webrtc 模式不会执行任何操作
  DetachFromMediaSource();
  
  {
    std::lock_guard<std::mutex> lock(latch_mutex_);
    latch_count_ = 0;
  }
  latch_cv_.notify_all();
  
  // 停止 Jitter Buffer 定时器
  if (jitter_buffer_timer_) {
    jitter_buffer_timer_.reset();
  }
  if (jitter_buffer_) {
    jitter_buffer_->Clear();
    jitter_buffer_.reset();
  }
  
  WebrtcTransportManager::GetInstance().Remove(shared_from_this());
}

// JitterBufferObserver 接口实现
void WebrtcTransport::OnRtpPacketOutput(RtpPacket* rtp_packet) {
  if (!rtp_packet) {
    return;
  }
  
  // 从排序后的 RTP 包中提取信息
  uint8_t payload_type = rtp_packet->GetPayloadType();
  
  // 如果是 relay 模式，前几个包打印详细日志
  if (webrtc_media_source_) {
    static uint32_t jitter_output_count = 0;
    jitter_output_count++;
    if (jitter_output_count <= 10) {
      spdlog::info("[W2R_RELAY] WebrtcTransport: Jitter Buffer output RTP packet #{} (streamId: {}, seq: {}, payload_type: {})", 
                   jitter_output_count, stream_id_, rtp_packet->GetSequenceNumber(), payload_type);
    }
  }
  
  // 根据 payload_type 选择解包器
  if (h264_payload_types_.find(payload_type) != h264_payload_types_.end() && h264_depacketizer_) {
    // H.264 解包
    auto packet = h264_depacketizer_->Depacketize(rtp_packet);
    // 解包器内部会通过 observer_->OnMediaPacketDepacketized 自动调用 OnRtpDepacketized
    (void)packet;  // 避免未使用变量警告
  } else if (payload_type == rtp_opus_payload_ && opus_depacketizer_) {
    // Opus 解包
    auto packet = opus_depacketizer_->Depacketize(rtp_packet);
    if (packet) {
      OnRtpDepacketized(*packet);
    }
  } else if (payload_type == 51 && h264_depacketizer_) {
    // 【关键修复】payload_type 51 可能是浏览器动态生成的 H.264 payload type
    // 检查 payload 是否包含 H.264 数据，如果是则解包
    uint32_t header_offset = rtp_packet->GetHeaderOffset();
    uint32_t total_size = rtp_packet->Size();
    if (total_size > header_offset) {
      const uint8_t* payload = rtp_packet->Data() + header_offset;
      uint32_t payload_size = total_size - header_offset;
      
      // 检查是否是 H.264 数据（检查第一个字节的 NAL type）
      if (payload_size >= 1) {
        uint8_t nal_type = payload[0] & 0x1F;
        // 如果是有效的 NAL type（1-23 是 Single NALU，24 是 STAP-A，28 是 FU-A）
        if ((nal_type >= 1 && nal_type <= 23) || nal_type == 24 || nal_type == 28) {
          // 是 H.264 数据，尝试解包
          auto packet = h264_depacketizer_->Depacketize(rtp_packet);
          (void)packet;  // 避免未使用变量警告
          return;
        }
      }
    }
    // 不是 H.264 数据，记录为未知
    static uint32_t unknown_payload_count = 0;
    unknown_payload_count++;
    if (unknown_payload_count <= 10 || unknown_payload_count % 100 == 0) {
      spdlog::warn("[W2R_DEBUG] WebrtcTransport::OnRtpPacketOutput: Unknown payload type: {}, seq: {}", 
                   payload_type, rtp_packet->GetSequenceNumber());
    }
  } else {
    // 未知的 payload type，记录日志
    static uint32_t unknown_payload_count = 0;
    unknown_payload_count++;
    if (unknown_payload_count <= 10 || unknown_payload_count % 100 == 0) {
      spdlog::warn("[W2R_DEBUG] WebrtcTransport::OnRtpPacketOutput: Unknown payload type: {}, seq: {}", 
                   payload_type, rtp_packet->GetSequenceNumber());
    }
  }
}

void WebrtcTransport::OnRtpPacketLost(uint16_t seq_num) {
  // 包丢失，请求关键帧（PLI）
  // 注意：这里可以发送 PLI 请求，但需要知道 SSRC
  // 目前先记录日志，后续可以扩展
  static uint32_t lost_count = 0;
  lost_count++;
  if (lost_count <= 10 || lost_count % 100 == 0) {
    spdlog::warn("[W2R_DEBUG] WebrtcTransport::OnRtpPacketLost: Packet lost, seq: {}, count: {}", 
                 seq_num, lost_count);
  }
  
  // TODO: 发送 PLI 请求关键帧（需要实现 RTCP PLI 包发送）
  // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 1
}

// Timer::Listener 接口实现
void WebrtcTransport::OnTimerTimeout() {
  // 定期检查 Jitter Buffer 并输出连续的包
  if (jitter_buffer_) {
    jitter_buffer_->CheckAndOutput();
    // 重新启动定时器
    if (jitter_buffer_timer_) {
      jitter_buffer_timer_->AsyncWait(100);  // 每 100ms 检查一次
    }
  }
}