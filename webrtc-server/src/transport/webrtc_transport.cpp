#include "webrtc_transport.h"

#include "sdptransform/json.hpp"
#include "sdptransform/sdptransform.hpp"
#include "dtls_context.h"
#include "media_source_manager.h"
#include "webrtc_transport_manager.h"
#include "server_config.h"
#include "stun_message.h"
#include "shared_udp_socket.h"
#include "utils.h"

// 全局变量：控制日志打印频率
static const int kLogVideoPacketInterval = 300;   // 视频包打印间隔
static const int kLogAudioPacketInterval = 1000;  // 音频包打印间隔
static const int kLogRtpPacketInterval = 1000;    // RTP包打印间隔

WebrtcTransport::WebrtcTransport(const std::string& stream_id)
    : connection_established_(false), stream_id_{stream_id}, use_shared_socket_(false) {}

void WebrtcTransport::OnMediaPacketGenerated(MediaPacket::Pointer packet) {
  std::unique_lock<std::mutex> lock(latch_mutex_);
  latch_cv_.wait(lock, [this] { return latch_count_ == 0; });
  if (connection_established_) {
    if (packet->PacketType() == MediaPacket::Type::kVideo) {
      static int video_count = 0;
      video_count++;
      if (video_count % kLogVideoPacketInterval == 0) {
        spdlog::debug("WebrtcTransport: received {} video packets, connection established", video_count);
      }
      message_loop_.post(
          std::bind(&WebrtcTransport::OnIncomingH264Packet, this, packet));
    } else {
      static int audio_count = 0;
      audio_count++;
      if (audio_count % kLogAudioPacketInterval == 0) {
        spdlog::debug("WebrtcTransport: received {} audio packets, connection established", audio_count);
      }
      message_loop_.post(
          std::bind(&WebrtcTransport::OnIncomingOpusPacket, this, packet));
    }
  } else {
    spdlog::warn(
        "The connection was not established when the media package was "
        "written. Waiting for DTLS handshake...");
  }
}

void WebrtcTransport::OnMediaSouceEnd() {
  Shutdown();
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
  
  // 创建 work_guard 防止 message_loop_.run() 立即退出
  // 在共享 socket 模式下，message_loop 没有 async 操作，需要 work_guard 保持活跃
  work_guard_.reset(new asio::executor_work_guard<asio::io_context::executor_type>(
      message_loop_.get_executor()));
  
  if (work_thread_.get_id() == std::thread::id())
    work_thread_ = std::thread([this] { message_loop_.run(); });
  return true;
}

WebrtcTransport::~WebrtcTransport() {
  auto media_source = MediaSourceManager::GetInstance().Query(stream_id_);
  if (media_source)
    media_source->DeregisterObserver(this);
  spdlog::debug("Call WebrtcTransport's destructor.");
}

void WebrtcTransport::Stop() {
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
    spdlog::error("There is no media in offer SDP.");
    return false;
  }

  auto media = session.at("media");
  rtp_h264_payload_ = -1;
  rtp_h264_rtx_payload_ = -1;
  rtp_opus_payload_ = -1;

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
        }
      }
    }

    if (media[i].at("type") == "video") {
      auto& video = media[i];
      if (video.find("rtp") == video.end())
        return false;
      auto& video_rtp = video.at("rtp");
      for (auto& rtp_item : video_rtp) {
        if (rtp_item.at("codec") == "H264") {
          rtp_h264_payload_ = rtp_item.at("payload");
        }
      }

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
    }
  }

  if (rtp_opus_payload_ == -1 || rtp_h264_rtx_payload_ == -1 || rtp_h264_payload_ == -1)
    return false;
  return true;
}

std::string WebrtcTransport::CreateAnswer() {
  const uint32_t video_h264_ssrc = 12345678;
  const uint32_t video_h264_rtx_ssrc = 9527;
  const uint32_t audio_opus_ssrc = 87654321;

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
    groups[0]["mids"] = "0 1";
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
    video_media["payloads"] = std::to_string(rtp_h264_payload_) + " " +
                              std::to_string(rtp_h264_rtx_payload_);
    answe_jsonr["media"][0] = video_media;

    nlohmann::json video_connection;
    video_connection["version"] = 4;
    video_connection["ip"] = "0.0.0.0";
    answe_jsonr["media"][0]["connection"] = video_connection;

    answe_jsonr["media"][0]["mid"] = "0";
    answe_jsonr["media"][0]["direction"] = "sendonly";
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

    nlohmann::json video_h264_rtx;
    video_h264_rtx["payload"] = rtp_h264_rtx_payload_;
    video_h264_rtx["codec"] = "rtx";
    video_h264_rtx["rate"] = 90000;
    answe_jsonr["media"][0]["rtp"][1] = video_h264_rtx;
    nlohmann::json fmtp;
    fmtp[0]["payload"] = rtp_h264_rtx_payload_;
    fmtp[0]["config"] = "apt=" + std::to_string(rtp_h264_payload_);
    answe_jsonr["media"][0]["fmtp"] = fmtp;

    answe_jsonr["media"][0]["candidates"] = nlohmann::json::array();
    answe_jsonr["media"][0]["candidates"][0] = candidate;

    nlohmann::json ssrc_groups;
    ssrc_groups[0]["semantics"] = "FID";
    ssrc_groups[0]["ssrcs"] = std::to_string(video_h264_ssrc) + " " + std::to_string(video_h264_rtx_ssrc);
    answe_jsonr["media"][0]["ssrcGroups"] = ssrc_groups;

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

    {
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
      answe_jsonr["media"][1]["direction"] = "sendonly";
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
    }

    answer = sdptransform::write(answe_jsonr);
  } catch (std::exception& e) {
    spdlog::error("{}", e.what());
  }

  media_stream_ = std::make_unique<MediaStream>(message_loop_, this);
  StreamTrack::RtpParams video_rtp_params;
  video_rtp_params.ssrc = video_h264_ssrc;
  video_rtp_params.clock_rate = 90000;
  video_rtp_params.payload_type = rtp_h264_payload_;
  video_rtp_params.rtx_ssrc = video_h264_rtx_ssrc;
  video_rtp_params.rtx_payload_type = rtp_h264_rtx_payload_;
  video_rtp_params.is_rtx_enabled = true;
  video_rtp_params.is_nack_enable_ = true;
  video_rtp_params.media_type = StreamTrack::RtpParams::MediaType::kVideo;
  media_stream_->AddStreamTrack(video_rtp_params);
  StreamTrack::RtpParams audio_rtp_params;
  audio_rtp_params.ssrc = audio_opus_ssrc;
  audio_rtp_params.clock_rate = 48000;
  audio_rtp_params.payload_type = rtp_opus_payload_;
  audio_rtp_params.is_nack_enable_ = true;
  audio_rtp_params.media_type = StreamTrack::RtpParams::MediaType::kAudio;
  media_stream_->AddStreamTrack(audio_rtp_params);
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
  if (rtp_count % kLogRtpPacketInterval == 0) {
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
  
  memcpy(protect_buffer_, data, size);
  int length = 0;
  send_srtp_session_->ProtectRtp(protect_buffer_, size, 65536, &length);

  if (use_shared_socket_) {
    SharedUdpSocket::GetInstance().SendData(reinterpret_cast<uint8_t*>(protect_buffer_), length, selected_endpoint_);
  } else if (udp_socket_) {
    udp_socket_->SendData(reinterpret_cast<uint8_t*>(protect_buffer_), length, &selected_endpoint_);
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
  // spdlog::info("WebrtcTransport: processing {} bytes from {}:{}, use_shared={}, selected_port={}", 
  //              len, remote_ep.address().to_string(), remote_ep.port(),
  //              use_shared_socket_, selected_endpoint_.port());
  
  // 如果是共享 socket 模式，在收到第一个数据包时注册 endpoint
  if (use_shared_socket_ && selected_endpoint_.port() == 0) {
    selected_endpoint_ = remote_ep;
    SharedUdpSocket::GetInstance().RegisterClient(selected_endpoint_, this);
    spdlog::info("WebrtcTransport: auto-registered endpoint {}:{} from first packet",
                 selected_endpoint_.address().to_string(), selected_endpoint_.port());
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
    int length = 0;
    if (!recv_srtp_session_->UnprotectRtcp(data, len, &length)) {
      spdlog::warn("Failed to unprotect the incoming RTCP packet.");
    }
    media_stream_->ReceiveRctp(data, length);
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
  spdlog::info("WebrtcTransport: ICE connection completed, endpoint: {}:{}",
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
  spdlog::debug("DTLS ready.");
  if (!send_srtp_session_->Init(false, suite, localMasterKey,
                                localMasterKeySize))
    spdlog::error("Srtp send session init failed.");
  if (!recv_srtp_session_->Init(true, suite, remoteMasterKey,
                                remoteMasterKeySize))
    spdlog::error("Srtp revc session init failed.");
  connection_established_ = true;
  {
    std::lock_guard<std::mutex> lock(latch_mutex_);
    latch_count_ = 0;
  }
  latch_cv_.notify_all();
  spdlog::info("WebrtcTransport: connection established, ready to send media packets");
}

void WebrtcTransport::OnDtlsTransportError() {
  spdlog::error("Dtls setup error.");
  Shutdown();
}

void WebrtcTransport::OnDtlsTransportShutdown() {
  spdlog::debug("Dtls is shutdown.");
  Shutdown();
}

void WebrtcTransport::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(latch_mutex_);
    latch_count_ = 0;
  }
  latch_cv_.notify_all();
  WebrtcTransportManager::GetInstance().Remove(shared_from_this());
}