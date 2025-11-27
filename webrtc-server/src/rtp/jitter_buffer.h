#pragma once

#include <cstdint>
#include <memory>
#include <map>
#include <vector>
#include <functional>
#include "rtp_packet.h"

// RTP 序列号模数（16位序列号，2^16 = 65536）
constexpr uint32_t RTP_SEQ_MOD = 1 << 16;

// RTP 包信息前向声明（实际定义在 .cpp 文件中）
struct RtpPacketInfo;

// Jitter Buffer 回调接口
class JitterBufferObserver {
 public:
  virtual ~JitterBufferObserver() = default;
  
  // 输出排序后的 RTP 包
  virtual void OnRtpPacketOutput(RtpPacket* rtp_packet) = 0;
  
  // 包丢失回调（用于请求关键帧）
  virtual void OnRtpPacketLost(uint16_t seq_num) = 0;
};

// Jitter Buffer 类：处理 RTP 包乱序和网络抖动
class JitterBuffer {
 public:
  JitterBuffer(JitterBufferObserver* observer);
  ~JitterBuffer();

  // 输入 RTP 包（可能乱序）
  void InputRtpPacket(RtpPacket* rtp_packet);

  // 检查并输出连续的包（由定时器调用）
  void CheckAndOutput();

  // 设置超时时间（毫秒）
  void SetTimeout(int64_t timeout_ms) { timeout_ms_ = timeout_ms; }

  // 获取缓冲区大小
  size_t GetBufferSize() const { return rtp_packets_map_.size(); }

  // 清空缓冲区
  void Clear();

 private:
  // 初始化序列号
  void InitSeq(uint16_t seq);

  // 更新序列号，返回扩展序列号和是否需要重置
  bool UpdateSeq(uint16_t seq, int64_t& extend_seq, bool& reset);

  // 输出包
  void OutputPacket(RtpPacket* rtp_packet, int64_t extend_seq);

  // 检查超时
  void CheckTimeout();

  // 报告丢失
  void ReportLost(uint16_t seq_num);


  JitterBufferObserver* observer_{nullptr};

  // 序列号管理
  bool init_flag_{false};
  uint16_t base_seq_{0};
  uint16_t max_seq_{0};
  uint32_t bad_seq_{RTP_SEQ_MOD + 1};  // 初始化为无效值
  uint32_t cycles_{0};  // 序列号回绕计数

  // 输出序列号（扩展序列号）
  int64_t output_seq_{0};

  // 排序缓冲区：key 是扩展序列号，value 是 RTP 包信息
  std::map<int64_t, std::unique_ptr<RtpPacketInfo>> rtp_packets_map_;

  // 超时时间（毫秒）
  int64_t timeout_ms_{100};  // 默认 100ms

  // 丢失报告时间戳（避免频繁报告）
  int64_t last_lost_report_ts_{0};
  static constexpr int64_t kLostReportIntervalMs = 500;  // 500ms 报告一次

  // RTP 包数据缓冲区（用于复制 RTP 包）
  std::vector<std::vector<uint8_t>> packet_buffers_;
  size_t buffer_index_{0};
  static constexpr size_t kBufferPoolSize = 2000;
  static constexpr size_t kMaxRtpPacketSize = 1500;
};

