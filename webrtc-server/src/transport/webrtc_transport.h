#pragma once

#include <asio.hpp>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <cstddef>
#include <cstdint>

#include "dtls_transport.h"
#include "ice_lite.h"
#include "media/media_packet.h"
#include "rtmp/rtmp_puller.h"
#include "media/media_stream.h"
#include "rtp_depacketizer.h"
#include "rtp/jitter_buffer.h"
#include "srtp_session.h"
#include "udp_socket.h"
#include "shared_udp_socket.h"
#include "timer.h"
#include "media/webrtc_media_source.h"

class WebrtcTransport : public std::enable_shared_from_this<WebrtcTransport>,
                        public UdpSocket::Observer,
                        public IceLite::Observer,
                        public DtlsTransport::Observer,
                        public MediaStream::Observer,
                        public RtmpPuller::Observer,
                        public WebrtcMediaSource::Observer,
                        public WebrtcMediaSource::RtpObserver,  // webrtc2webrtc 中继模式：直接转发 RTP 包
                        public JitterBufferObserver,
                        public Timer::Listener {
 public:
  WebrtcTransport(const std::string& stream_id);
  ~WebrtcTransport();

  std::string CreateAnswer();
  bool SetOffer(const std::string& offer);
  bool Start();
  void Stop();

  /**
   * @brief Get the count of RTP packets sent.
   * @return Number of RTP packets sent.
   */
  uint64_t GetRtpPacketCount() const;

  /**
   * @brief Get the average delay in milliseconds.
   * @return Average delay in milliseconds, or 0 if no samples.
   */
  uint64_t GetAverageDelayMs() const;

  /**
   * @brief 获取已发送的 PLI 次数（用于监控）
   */
  uint64_t GetPliRequestCount() const { return pli_request_count_.load(); }

  /**
   * @brief 获取流 ID
   */
  const std::string& GetStreamId() const { return stream_id_; }

  // RTP 接收端观察者接口
  class RtpReceiverObserver {
   public:
    virtual void OnRtpMediaPacket(MediaPacket::Pointer packet) = 0;
  };

  // 注册 RTP 接收观察者（用于接收解包后的媒体包）
  void RegisterRtpReceiverObserver(RtpReceiverObserver* observer);

  /**
   * @brief 设置 WebRTC 媒体源（用于 webrtc2webrtc 推流端）
   * 当收到媒体包时，会转发给媒体源
   */
  void SetMediaSource(class WebrtcMediaSource* media_source);

  /**
   * @brief 设置 WebRTC 媒体源（用于 webrtc2webrtc 观看端，作为 RTP 观察者）
   * 用于保存引用，以便析构时注销 RTP 观察者
   */
  void SetMediaSourceAsRtpObserver(class WebrtcMediaSource* media_source);

  /**
   * @brief 设置强制使用的视频 SSRC（用于 webrtc2webrtc 中继模式同步 SSRC）
   * @param ssrc 强制使用的视频 SSRC，如果为 0 则使用默认值
   */
  void SetForcedVideoSsrc(uint32_t ssrc);

  /**
   * @brief 通过发送 PLI 请求远端关键帧
   * @param reason 触发原因，用于日志
   * @return 是否成功发送 PLI
   */
  bool RequestVideoKeyFrame(const std::string& reason);

 private:
  void WritePacket(char* buf, int len);
  void OnUdpSocketDataReceive(uint8_t* data,
                       size_t len,
                       udp::endpoint* remote_ep) override;
  void ProcessUdpDataInOwnThread(uint8_t* data,
                                 size_t len,
                                 const udp::endpoint& remote_ep);
  void OnUdpSocketError() override;
  void OnStunMessageSend(uint8_t* data,
                         size_t size,
                         udp::endpoint* ep) override;
  void OnIceConnectionCompleted() override;
  void OnIceConnectionError() override;
  void OnDtlsTransportSetup(SrtpSession::CipherSuite suite,
                            uint8_t* localMasterKey,
                            int localMasterKeySize,
                            uint8_t* remoteMasterKey,
                            int remoteMasterKeySize) override;
  void OnDtlsTransportError() override;
  void OnDtlsTransportShutdown() override;
  void OnDtlsTransportSendData(const uint8_t* data, size_t len) override;
  void OnRtpPacketSend(uint8_t* data, int size) override;
  void OnRtcpPacketSend(uint8_t* data, int size) override;
  void OnIncomingH264Packet(MediaPacket::Pointer packet);
  void OnIncomingOpusPacket(MediaPacket::Pointer packet);
  void OnMediaPacketGenerated(MediaPacket::Pointer packet) override;
  void OnMediaSouceEnd() override;  // RtmpPuller::Observer 接口（拼写错误但保持兼容）
  void OnMediaSourceEnd() override;  // WebrtcMediaSource::Observer 接口
  void OnRtpPacket(const uint8_t* data, size_t size) override;  // WebrtcMediaSource::RtpObserver 接口（webrtc2webrtc 中继模式）
  void ProcessDirectRtpPacket(const uint8_t* data, size_t size);
  void OnRtpDepacketized(MediaPacket::Pointer packet);
  void Shutdown();
  void RewriteOutgoingVideoSsrc(uint8_t* buffer, size_t size);
  void DetachFromMediaSource();  // 提前注销 RTP 观察者，避免析构时悬空指针访问

  std::unique_ptr<SrtpSession> send_srtp_session_;
  std::unique_ptr<SrtpSession> recv_srtp_session_;
  std::unique_ptr<UdpSocket> udp_socket_;
  std::unique_ptr<IceLite> ice_lite_;
  std::unique_ptr<DtlsTransport> dtls_transport_;
  udp::endpoint selected_endpoint_;
  bool use_shared_socket_;

  char protect_buffer_[65536];
  bool connection_established_;
  bool dtls_ready_{false};
  std::unique_ptr<MediaStream> media_stream_;
  asio::io_context message_loop_;
  std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> work_guard_;
  std::thread work_thread_;
  int32_t rtp_h264_payload_{-1};
  int32_t rtp_h264_rtx_payload_{-1};
  int32_t rtp_opus_payload_{-1};
  
  // 支持所有 H.264 payload types（浏览器可能使用不同的 payload type）
  // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 2
  std::set<int32_t> h264_payload_types_;
  
  // RTP 解包器
  std::unique_ptr<H264RtpDepacketizer> h264_depacketizer_;
  std::unique_ptr<OpusRtpDepacketizer> opus_depacketizer_;
  
  // RTP 解包器观察者（用于接收解包后的 MediaPacket）
  class RtpDepacketizerObserver : public RtpDepacketizer::Observer {
   public:
    RtpDepacketizerObserver(WebrtcTransport* transport) : transport_(transport) {}
    void OnMediaPacketDepacketized(MediaPacket::Pointer packet) override {
      if (transport_) {
        transport_->OnRtpDepacketized(packet);
      }
    }
   private:
    WebrtcTransport* transport_;
  };
  std::unique_ptr<RtpDepacketizerObserver> depacketizer_observer_;
  
  // RTP 接收观察者（用于通知外部，如 RtmpPusher）
  RtpReceiverObserver* rtp_receiver_observer_{nullptr};
  
  // WebRTC 媒体源（用于 webrtc2webrtc 推流端，转发媒体包给拉流端）
  WebrtcMediaSource* webrtc_media_source_{nullptr};
  
  // WebRTC 媒体源（用于 webrtc2webrtc 观看端，作为 RTP 观察者注册）
  // 注意：观看端通过 RegisterRtpObserver 注册，需要保存引用以便析构时注销
  WebrtcMediaSource* webrtc_media_source_as_rtp_observer_{nullptr};
  
  // Jitter Buffer（用于 RTP 包排序）
  std::unique_ptr<JitterBuffer> jitter_buffer_;
  std::unique_ptr<Timer> jitter_buffer_timer_;
  
  // JitterBufferObserver 接口实现
  void OnRtpPacketOutput(RtpPacket* rtp_packet) override;
  void OnRtpPacketLost(uint16_t seq_num) override;
  bool SendPictureLossIndication();
  
  // Timer::Listener 接口实现
  void OnTimerTimeout() override;
  std::string ice_ufrag_;
  std::string ice_pwd_;
  std::string fingerprint_type_;
  std::string fingerprint_hash_;
  std::string remote_setup_;
  std::string stream_id_;
  std::mutex latch_mutex_;
  std::condition_variable latch_cv_;
  int latch_count_{1};
  
  // 统计信息（线程安全）
  std::atomic<uint64_t> rtp_packet_count_{0};
  std::atomic<uint64_t> total_delay_ms_{0};
  std::atomic<uint64_t> delay_sample_count_{0};
  
  // 用于延迟统计：记录最近接收的 MediaPacket 时间戳
  std::mutex packet_timestamps_mutex_;
  int64_t last_media_packet_receive_time_{0};  // 最近接收 MediaPacket 的时间戳
  
  // 浏览器的视频 SSRC（从 offer SDP 中提取，用于发送 PLI 请求关键帧）
  // 参考：docs/webrtc2rtmp实现文档.md - 问题解决记录 - 问题 1
  uint32_t remote_video_ssrc_{0};
  uint32_t local_video_ssrc_{0};
  uint32_t forced_video_ssrc_{0};  // webrtc2webrtc 中继模式：强制使用的视频 SSRC（从推流端同步）

  // 关键帧监控
  int64_t first_video_packet_time_ms_{0};
  int64_t last_video_keyframe_time_ms_{0};
  int64_t last_pli_request_time_ms_{0};
  bool awaiting_keyframe_{false};
  int64_t keyframe_timeout_ms_{2000};
  int64_t pli_cooldown_ms_{1000};
  std::atomic<uint64_t> pli_request_count_{0};
  std::atomic<uint64_t> video_keyframe_count_{0};
};