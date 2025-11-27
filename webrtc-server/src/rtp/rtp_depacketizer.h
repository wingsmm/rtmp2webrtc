#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <map>
#include <vector>
#include <deque>
#include <cstdint>

#include "media/media_packet.h"
#include "rtp_packet.h"
#include "timer.h"

// RTP 解包器基类
class RtpDepacketizer {
 public:
  class Observer {
   public:
    virtual void OnMediaPacketDepacketized(MediaPacket::Pointer packet) = 0;
  };

  RtpDepacketizer(uint32_t clock_rate, Observer* observer);
  virtual ~RtpDepacketizer() = default;

  // 解包 RTP 包，返回空表示需要等待更多包
  virtual std::optional<MediaPacket::Pointer> Depacketize(RtpPacket* rtp_packet) = 0;

  void SetObserver(Observer* observer);

 protected:
  Observer* observer_{nullptr};
  uint32_t clock_rate_{0};  // 时间戳时钟频率
};

// H264 RTP 解包器
class H264RtpDepacketizer : public RtpDepacketizer, public Timer::Listener {
 public:
  H264RtpDepacketizer(uint32_t clock_rate, Observer* observer, asio::io_context& io_context);
  ~H264RtpDepacketizer() override;

  std::optional<MediaPacket::Pointer> Depacketize(RtpPacket* rtp_packet) override;

  // Timer::Listener 接口
  void OnTimerTimeout() override;

 private:
  // FU-A 分片信息（按接收顺序存储）
  struct FuAFragment {
    uint32_t timestamp;
    uint8_t nalu_type;
    std::vector<uint8_t> data;
    bool has_start{false};
    bool has_end{false};
    int64_t last_update_time{0};
    int64_t extend_seq{0};  // 扩展序列号
    uint8_t f{0};  // F 位
    uint8_t nri{0};  // NRI 位
  };

  std::optional<MediaPacket::Pointer> ProcessSingleNalu(const uint8_t* payload, 
                                                         size_t payload_size,
                                                         uint32_t timestamp);

  std::optional<MediaPacket::Pointer> ProcessFuA(const uint8_t* payload,
                                                   size_t payload_size,
                                                   uint16_t seq_num,
                                                   uint32_t timestamp);

  std::optional<MediaPacket::Pointer> ProcessStapA(const uint8_t* payload,
                                                    size_t payload_size,
                                                    uint32_t timestamp);

  void CleanupTimeoutFragments();

  // 检查扩展序列号连续性（参考 cpp_media_server）
  bool CheckExtendSeq(int64_t extend_seq);

  // 计算扩展序列号（从16位序列号）
  int64_t CalculateExtendSeq(uint16_t seq_num);

  // 重组 FU-A 分片
  std::optional<MediaPacket::Pointer> ReassembleFuA();

  // FU-A 分片队列（按接收顺序存储，参考 cpp_media_server）
  std::deque<FuAFragment> fu_a_queue_;

  // 扩展序列号管理（参考 cpp_media_server）
  bool init_flag_{false};
  int64_t last_extend_seq_{0};

  // 定时器（用于定期清理超时分片）
  std::unique_ptr<Timer> cleanup_timer_;
  asio::io_context& io_context_;

  // 超时时间（毫秒，参考 cpp_media_server 使用 600ms）
  static constexpr int64_t kFragmentTimeoutMs = 600;
  static constexpr int64_t kCleanupIntervalMs = 100;  // 每 100ms 清理一次
};

// Opus RTP 解包器
class OpusRtpDepacketizer : public RtpDepacketizer {
 public:
  OpusRtpDepacketizer(uint32_t clock_rate, Observer* observer);
  ~OpusRtpDepacketizer() override;

  std::optional<MediaPacket::Pointer> Depacketize(RtpPacket* rtp_packet) override;

 private:
  // Opus 包通常不需要重组，直接提取即可
};

