#include "jitter_buffer.h"
#include "utils.h"
#include <spdlog/spdlog.h>
#include <cstring>

// RTP 包信息结构
struct RtpPacketInfo {
  std::vector<uint8_t> data;  // RTP 包数据副本
  uint32_t ssrc;
  uint16_t seq_num;
  uint32_t timestamp;
  uint32_t header_offset;
  int64_t extend_seq;
  int64_t receive_time_ms;

  RtpPacketInfo(RtpPacket* pkt, int64_t ext_seq, int64_t recv_time)
      : ssrc(pkt->GetSsrc()),
        seq_num(pkt->GetSequenceNumber()),
        timestamp(pkt->GetTimestamp()),
        header_offset(pkt->GetHeaderOffset()),
        extend_seq(ext_seq),
        receive_time_ms(recv_time) {
    // 复制 RTP 包数据
    data.resize(pkt->Size());
    memcpy(data.data(), pkt->Data(), pkt->Size());
  }

  // 从 RtpPacketInfo 创建 RtpPacket（用于输出）
  RtpPacket ToRtpPacket() const {
    return RtpPacket(ssrc, seq_num, timestamp, header_offset,
                     const_cast<uint8_t*>(data.data()), data.size());
  }
};

JitterBuffer::JitterBuffer(JitterBufferObserver* observer)
    : observer_(observer), timeout_ms_(600) {  // 默认 600ms 超时，参考 cpp_media_server
  // 预分配缓冲区池
  packet_buffers_.reserve(kBufferPoolSize);
  for (size_t i = 0; i < kBufferPoolSize; i++) {
    packet_buffers_.emplace_back(kMaxRtpPacketSize);
  }
}

JitterBuffer::~JitterBuffer() {
  Clear();
}

void JitterBuffer::InputRtpPacket(RtpPacket* rtp_packet) {
  if (!rtp_packet || !observer_) {
    return;
  }

  int64_t extend_seq = 0;
  bool reset = false;
  bool first_pkt = false;
  int64_t recv_time_ms = TimeMillis();

  // 复制 RTP 包数据
  size_t buffer_index = (buffer_index_++) % kBufferPoolSize;
  if (buffer_index >= packet_buffers_.size()) {
    packet_buffers_.emplace_back(kMaxRtpPacketSize);
  }
  std::vector<uint8_t>& buffer = packet_buffers_[buffer_index];
  buffer.resize(rtp_packet->Size());
  memcpy(buffer.data(), rtp_packet->Data(), rtp_packet->Size());

  // 创建临时 RtpPacket 用于序列号处理
  RtpPacket temp_pkt(rtp_packet->GetSsrc(),
                      rtp_packet->GetSequenceNumber(),
                      rtp_packet->GetTimestamp(),
                      rtp_packet->GetHeaderOffset(),
                      buffer.data(),
                      buffer.size());

  if (!init_flag_) {
    init_flag_ = true;
    InitSeq(temp_pkt.GetSequenceNumber());
    reset = true;
    first_pkt = true;
    extend_seq = temp_pkt.GetSequenceNumber();
  } else {
    bool bad_pkt = UpdateSeq(temp_pkt.GetSequenceNumber(), extend_seq, reset);
    if (!bad_pkt) {
      // 无效包，丢弃
      return;
    }
    if (reset) {
      init_flag_ = false;
    }
  }

  // 创建 RtpPacketInfo
  auto pkt_info = std::make_unique<RtpPacketInfo>(&temp_pkt, extend_seq, recv_time_ms);

  if (reset) {
    // 如果 RTC 客户端重置，报告丢失（用于请求关键帧）
    ReportLost(pkt_info->seq_num);
  }

  // 如果是第一个包或重置，直接输出
  if (first_pkt || reset) {
    OutputPacket(&temp_pkt, extend_seq);
    return;
  }

  // 如果序列号连续，立即输出
  if ((output_seq_ + 1) == extend_seq) {
    OutputPacket(&temp_pkt, extend_seq);

    // 检查缓冲区中是否有连续的包
    for (auto iter = rtp_packets_map_.begin(); iter != rtp_packets_map_.end();) {
      int64_t pkt_extend_seq = iter->first;
      if ((output_seq_ + 1) == pkt_extend_seq) {
        spdlog::debug("[W2R_DEBUG] JitterBuffer: Output buffered packet, seq: {}", pkt_extend_seq);
        RtpPacket buffered_pkt = iter->second->ToRtpPacket();
        OutputPacket(&buffered_pkt, pkt_extend_seq);
        iter = rtp_packets_map_.erase(iter);
        continue;
      }
      break;
    }
    return;
  } else if (extend_seq <= output_seq_) {
    // 旧包，丢弃
    spdlog::debug("[W2R_DEBUG] JitterBuffer: Discarding old packet, seq: {}, output_seq: {}", 
                  extend_seq, output_seq_);
    return;
  }

  // 乱序包，放入缓冲区
  rtp_packets_map_[extend_seq] = std::move(pkt_info);
  spdlog::debug("[W2R_DEBUG] JitterBuffer: Buffering out-of-order packet, seq: {}, buffer_size: {}, output_seq: {}", 
                extend_seq, rtp_packets_map_.size(), output_seq_);

  CheckTimeout();
}

void JitterBuffer::CheckAndOutput() {
  CheckTimeout();
}

void JitterBuffer::CheckTimeout() {
  if (rtp_packets_map_.empty()) {
    return;
  }

  int64_t now_ms = TimeMillis();
  for (auto iter = rtp_packets_map_.begin(); iter != rtp_packets_map_.end();) {
    auto& pkt_info = iter->second;
    int64_t diff_t = now_ms - pkt_info->receive_time_ms;

    if (diff_t > timeout_ms_) {
      // 超时，输出包并报告丢失
      spdlog::warn("[W2R_DEBUG] JitterBuffer: Timeout output, seq: {}, delay: {}ms", 
                   pkt_info->extend_seq, diff_t);
      RtpPacket pkt = pkt_info->ToRtpPacket();
      OutputPacket(&pkt, pkt_info->extend_seq);
      ReportLost(pkt_info->seq_num);
      iter = rtp_packets_map_.erase(iter);
      continue;
    }

    // 检查是否有连续的包可以输出
    if ((output_seq_ + 1) == pkt_info->extend_seq) {
      RtpPacket pkt = pkt_info->ToRtpPacket();
      OutputPacket(&pkt, pkt_info->extend_seq);
      iter = rtp_packets_map_.erase(iter);
      continue;
    }

    iter++;
  }
}

void JitterBuffer::OutputPacket(RtpPacket* rtp_packet, int64_t extend_seq) {
  output_seq_ = extend_seq;
  if (observer_) {
    observer_->OnRtpPacketOutput(rtp_packet);
  }
}

void JitterBuffer::ReportLost(uint16_t seq_num) {
  int64_t now_ms = TimeMillis();

  // 避免频繁报告（每 500ms 报告一次）
  if (now_ms - last_lost_report_ts_ > kLostReportIntervalMs) {
    last_lost_report_ts_ = now_ms;
    if (observer_) {
      observer_->OnRtpPacketLost(seq_num);
    }
  }
}

void JitterBuffer::InitSeq(uint16_t seq) {
  base_seq_ = seq;
  max_seq_ = seq;
  bad_seq_ = RTP_SEQ_MOD + 1;  // 初始化为无效值
  cycles_ = 0;
}

bool JitterBuffer::UpdateSeq(uint16_t seq, int64_t& extend_seq, bool& reset) {
  const int MAX_DROPOUT = 3000;
  const int MAX_MISORDER = 100;

  uint16_t udelta = seq - max_seq_;

  reset = false;

  if (udelta < MAX_DROPOUT) {
    // 顺序包，允许的间隔内
    if (seq < max_seq_) {
      // 序列号回绕，计数另一个 64K 周期
      cycles_ += RTP_SEQ_MOD;
    }
    max_seq_ = seq;
  } else if (udelta <= RTP_SEQ_MOD - MAX_MISORDER) {
    // 序列号发生了非常大的跳跃
    if (seq == bad_seq_) {
      // 两个连续包，假设对方重启了，重新同步
      InitSeq(seq);
      reset = true;
      extend_seq = cycles_ + seq;
      return true;
    } else {
      bad_seq_ = (seq + 1) & (RTP_SEQ_MOD - 1);
      return false;  // 无效包
    }
  } else {
    // 重复或乱序包
  }

  extend_seq = cycles_ + seq;
  return true;
}

void JitterBuffer::Clear() {
  rtp_packets_map_.clear();
  init_flag_ = false;
  output_seq_ = 0;
  base_seq_ = 0;
  max_seq_ = 0;
  bad_seq_ = RTP_SEQ_MOD + 1;
  cycles_ = 0;
}

