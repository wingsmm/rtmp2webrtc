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
#include "media_packet.h"
#include "media_source.h"
#include "media_stream.h"
#include "srtp_session.h"
#include "udp_socket.h"
#include "shared_udp_socket.h"

class WebrtcTransport : public std::enable_shared_from_this<WebrtcTransport>,
                        public UdpSocket::Observer,
                        public IceLite::Observer,
                        public DtlsTransport::Observer,
                        public MediaStream::Observer,
                        public MediaSource::Observer {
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
  void OnMediaSouceEnd() override;
  void Shutdown();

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
};