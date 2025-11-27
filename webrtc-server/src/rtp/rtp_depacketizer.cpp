#include "rtp_depacketizer.h"

#include "spdlog/spdlog.h"
#include "utils.h"
#include "media/media_packet_pool.h"
#include "byte_buffer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
}

// RTP 序列号模数（16位序列号，2^16 = 65536）
constexpr uint32_t RTP_SEQ_MOD = 1 << 16;

// H264 RTP payload 类型常量
const uint8_t kNalTypeMask = 0x1F;
const uint8_t kStapA = 24;
const uint8_t kFuA = 28;
const uint8_t kFuStart = 0x80;
const uint8_t kFuEnd = 0x40;

// RtpDepacketizer 基类实现
RtpDepacketizer::RtpDepacketizer(uint32_t clock_rate, Observer* observer)
    : clock_rate_(clock_rate), observer_(observer) {}

void RtpDepacketizer::SetObserver(Observer* observer) {
  observer_ = observer;
}

// H264RtpDepacketizer 实现
H264RtpDepacketizer::H264RtpDepacketizer(uint32_t clock_rate, Observer* observer, asio::io_context& io_context)
    : RtpDepacketizer(clock_rate, observer), io_context_(io_context) {
  // 创建定时器用于定期清理超时分片
  cleanup_timer_ = std::make_unique<Timer>(io_context_, this);
  cleanup_timer_->AsyncWait(kCleanupIntervalMs);
}

H264RtpDepacketizer::~H264RtpDepacketizer() {
  cleanup_timer_.reset();
  fu_a_queue_.clear();
}

std::optional<MediaPacket::Pointer> H264RtpDepacketizer::Depacketize(RtpPacket* rtp_packet) {
  if (!rtp_packet) {
    return std::nullopt;
  }

  // 计算扩展序列号
  uint16_t seq_num = rtp_packet->GetSequenceNumber();
  int64_t extend_seq = CalculateExtendSeq(seq_num);

  // 【关键修复】检查扩展序列号连续性（参考 cpp_media_server）
  if (!CheckExtendSeq(extend_seq)) {
    // 序列号不连续，清空 FU-A 队列并报告丢失
    if (!fu_a_queue_.empty()) {
      spdlog::warn("[W2R_DEBUG] H264RtpDepacketizer: Sequence number not continuous, clearing FU-A queue (size: {})", 
                   fu_a_queue_.size());
      fu_a_queue_.clear();
    }
    // 通知观察者包丢失（可以用于请求关键帧）
    // 注意：这里需要 Observer 接口支持，暂时先记录日志
    static uint32_t lost_count = 0;
    lost_count++;
    if (lost_count <= 10 || lost_count % 100 == 0) {
      spdlog::warn("[W2R_DEBUG] H264RtpDepacketizer: Packet lost detected, expected: {}, got: {}, count: {}", 
                   last_extend_seq_ + 1, extend_seq, lost_count);
    }
    last_extend_seq_ = extend_seq;
    return std::nullopt;
  }

  last_extend_seq_ = extend_seq;

  // 计算 RTP payload 的位置和大小
  uint32_t header_offset = rtp_packet->GetHeaderOffset();
  uint32_t total_size = rtp_packet->Size();
  
  if (total_size <= header_offset) {
    spdlog::warn("[W2R_DEBUG] H264RtpDepacketizer: RTP packet too small");
    return std::nullopt;
  }

  uint32_t payload_size = total_size - header_offset;
  const uint8_t* payload = rtp_packet->Data() + header_offset;

  if (payload_size < 1) {
    spdlog::warn("[W2R_DEBUG] H264RtpDepacketizer: Payload too small");
    return std::nullopt;
  }

  // 识别 payload 类型
  uint8_t nal_type = payload[0] & kNalTypeMask;
  uint32_t timestamp = rtp_packet->GetTimestamp();

  // 【关键修复】验证 NAL type 合法性
  // 只允许标准的 H.264 NAL types：
  // 1-5: VCL (视频编码层) NAL units
  // 6: SEI, 7: SPS, 8: PPS, 9: AUD (Access Unit Delimiter)
  // 24: STAP-A, 28: FU-A
  // 其他类型可能是 RTP header 解析错误导致的
  bool is_valid_nal_type = 
    (nal_type >= 1 && nal_type <= 9) ||  // 常见 NAL types
    nal_type == 24 ||  // STAP-A
    nal_type == 28;    // FU-A
  
  if (!is_valid_nal_type) {
    static uint32_t invalid_nal_count = 0;
    invalid_nal_count++;
    if (invalid_nal_count <= 20 || invalid_nal_count % 100 == 0) {
      spdlog::error("[W2R_DEBUG] H264RtpDepacketizer: INVALID NAL type {} - seq: {}, timestamp: {}, payload_size: {}, header_offset: {}, total_size: {}, payload[0]: 0x{:02x}", 
                   nal_type, seq_num, timestamp, payload_size, 
                   rtp_packet->GetHeaderOffset(), rtp_packet->Size(), payload[0]);
      // 打印 RTP header 前 20 字节用于诊断
      const uint8_t* raw_data = rtp_packet->Data();
      std::string header_hex;
      for (int i = 0; i < std::min(20, (int)rtp_packet->Size()); i++) {
        char buf[4];
        snprintf(buf, sizeof(buf), "%02x ", raw_data[i]);
        header_hex += buf;
      }
      spdlog::error("[W2R_DEBUG] RTP header (first 20 bytes): {}", header_hex);
    }
    return std::nullopt;
  }

  // 【日志优化】只在关键帧、SPS/PPS 或采样时打印详细日志
  bool is_key = (nal_type == 5);  // IDR 帧
  bool is_sps = (nal_type == 7);  // SPS
  bool is_pps = (nal_type == 8);  // PPS
  static uint32_t depacketize_count = 0;
  depacketize_count++;
  bool should_log_detail = is_key || is_sps || is_pps || (depacketize_count % 100 == 0);
  
  if (should_log_detail) {
    spdlog::debug("[W2R_DEBUG] H264RtpDepacketizer: Depacketizing #{} - nal_type: {}, seq: {}, timestamp: {}, payload_size: {}", 
                  depacketize_count, nal_type, seq_num, timestamp, payload_size);
  }

  if (nal_type >= 1 && nal_type <= 23) {
    // Single NAL Unit
    if (should_log_detail) {
      spdlog::debug("[W2R_DEBUG] H264RtpDepacketizer: Processing Single NALU");
    }
    return ProcessSingleNalu(payload, payload_size, timestamp);
  } else if (nal_type == kStapA) {
    // STAP-A 聚合包（通常包含 SPS/PPS，需要打印）
    spdlog::info("[W2R_DEBUG] H264RtpDepacketizer: Processing STAP-A (may contain SPS/PPS)");
    return ProcessStapA(payload, payload_size, timestamp);
  } else if (nal_type == kFuA) {
    // FU-A 分片（通常用于大帧，只在关键帧时打印）
    if (should_log_detail) {
      spdlog::debug("[W2R_DEBUG] H264RtpDepacketizer: Processing FU-A");
    }
    return ProcessFuA(payload, payload_size, seq_num, timestamp);
  } else {
    spdlog::warn("[W2R_DEBUG] H264RtpDepacketizer: Unsupported NAL type: {}", nal_type);
    return std::nullopt;
  }
}

std::optional<MediaPacket::Pointer> H264RtpDepacketizer::ProcessSingleNalu(
    const uint8_t* payload, size_t payload_size, uint32_t timestamp) {
  // Single NAL Unit：直接提取，添加起始码
  std::vector<uint8_t> nalu_data;
  nalu_data.reserve(payload_size + 4);
  
  // 添加起始码 0x00000001
  nalu_data.push_back(0x00);
  nalu_data.push_back(0x00);
  nalu_data.push_back(0x00);
  nalu_data.push_back(0x01);
  
  // 复制 NAL 单元数据
  nalu_data.insert(nalu_data.end(), payload, payload + payload_size);

  // 创建 AVPacket
  AVPacket av_packet;
  memset(&av_packet, 0, sizeof(av_packet));
  
  int ret = av_new_packet(&av_packet, nalu_data.size());
  if (ret < 0) {
    spdlog::error("H264RtpDepacketizer: Failed to allocate AVPacket buffer");
    return std::nullopt;
  }

  memcpy(av_packet.data, nalu_data.data(), nalu_data.size());
  av_packet.size = nalu_data.size();

  // 转换时间戳
  int64_t timestamp_ms = (int64_t)((double)timestamp / clock_rate_ * 1000);
  av_packet.pts = timestamp_ms;
  av_packet.dts = timestamp_ms;

  // 检查是否为关键帧（IDR 帧）或 SPS/PPS
  uint8_t nal_type = payload[0] & kNalTypeMask;
  bool is_key = (nal_type == 5);  // IDR 帧
  bool is_sps = (nal_type == 7);  // SPS
  bool is_pps = (nal_type == 8);  // PPS
  
  if (is_key) {
    av_packet.flags |= AV_PKT_FLAG_KEY;
    // 【日志优化】注释掉频繁的 H264 解包日志
    // spdlog::info("[W2R_DEBUG] H264RtpDepacketizer::ProcessSingleNalu: IDR frame detected (keyframe)");
  } else if (is_sps) {
    // spdlog::info("[W2R_DEBUG] H264RtpDepacketizer::ProcessSingleNalu: SPS detected (nal_type: 7)");
  } else if (is_pps) {
    // spdlog::info("[W2R_DEBUG] H264RtpDepacketizer::ProcessSingleNalu: PPS detected (nal_type: 8)");
  }

  // 创建 MediaPacket
  auto media_packet = MediaPacketPool::GetInstance().Acquire(&av_packet);
  media_packet->PacketType(MediaPacket::Type::kVideo);

  // 【日志优化】只在关键帧、SPS/PPS 时打印 debug 日志（常规 P 帧不打印）
  if (is_key || is_sps || is_pps) {
    spdlog::debug("[W2R_DEBUG] H264RtpDepacketizer::ProcessSingleNalu: Created MediaPacket, size: {}, timestamp: {}, is_key: {}", 
                  nalu_data.size(), timestamp_ms, is_key);
  }

  av_packet_unref(&av_packet);

  // 通知观察者
  if (observer_) {
    observer_->OnMediaPacketDepacketized(media_packet);
  }

  return media_packet;
}

std::optional<MediaPacket::Pointer> H264RtpDepacketizer::ProcessFuA(
    const uint8_t* payload, size_t payload_size, uint16_t seq_num, uint32_t timestamp) {
  if (payload_size < 2) {
    spdlog::warn("H264RtpDepacketizer: FU-A packet too small");
    return std::nullopt;
  }

  // 解析 FU-A 头部
  uint8_t fu_indicator = payload[0];
  uint8_t fu_header = payload[1];
  
  bool is_start = (fu_header & kFuStart) != 0;
  bool is_end = (fu_header & kFuEnd) != 0;
  uint8_t nalu_type = fu_header & kNalTypeMask;

  spdlog::debug("[W2R_DEBUG] H264RtpDepacketizer::ProcessFuA: seq: {}, timestamp: {}, nalu_type: {}, is_start: {}, is_end: {}", 
                seq_num, timestamp, nalu_type, is_start, is_end);

  // 提取 NAL 单元的 F 和 NRI 位（从 fu_indicator）
  uint8_t f = fu_indicator & 0x80;
  uint8_t nri = fu_indicator & 0x60;

  // 【关键修复】参考 cpp_media_server 的逻辑
  if (is_start && is_end) {
    // 异常情况：同时设置了 start 和 end 标志
    spdlog::error("[W2R_DEBUG] H264RtpDepacketizer::ProcessFuA: Both start and end flag are set, resetting");
    fu_a_queue_.clear();
      return std::nullopt;
    }

  if (is_start) {
    // 收到起始包，清空队列（参考 cpp_media_server）
    fu_a_queue_.clear();
  } else if (!is_start && fu_a_queue_.empty()) {
    // 不是起始包，但队列为空，可能是丢包
    spdlog::warn("[W2R_DEBUG] H264RtpDepacketizer::ProcessFuA: Non-start fragment without start packet, seq: {}", seq_num);
    return std::nullopt;
  }

  if (is_end && fu_a_queue_.empty()) {
    // 收到结束包，但队列为空
    spdlog::error("[W2R_DEBUG] H264RtpDepacketizer::ProcessFuA: End packet without start packet, resetting");
      return std::nullopt;
    }

  // 创建分片信息
  FuAFragment fragment;
  fragment.timestamp = timestamp;
  fragment.nalu_type = nalu_type;
  fragment.has_start = is_start;
  fragment.has_end = is_end;
  fragment.last_update_time = TimeMillis();
  fragment.extend_seq = CalculateExtendSeq(seq_num);
  fragment.f = f;
  fragment.nri = nri;

  // 添加分片数据（跳过 FU indicator 和 FU header）
  if (payload_size > 2) {
    fragment.data.assign(payload + 2, payload + payload_size);
  }

  // 添加到队列
  fu_a_queue_.push_back(fragment);
    
  // 如果收到结束包，尝试重组
  if (is_end) {
    return ReassembleFuA();
  }

  // 分片未完成，返回空
  return std::nullopt;
}

std::optional<MediaPacket::Pointer> H264RtpDepacketizer::ProcessStapA(
    const uint8_t* payload, size_t payload_size, uint32_t timestamp) {
  if (payload_size < 2) {
    spdlog::warn("H264RtpDepacketizer: STAP-A packet too small");
    return std::nullopt;
  }

  // STAP-A 格式：
  // [STAP-A header (1 byte)] [NAL1 size (2 bytes)] [NAL1 data] [NAL2 size (2 bytes)] [NAL2 data] ...
  
  const uint8_t* p = payload + 1;  // 跳过 STAP-A header
  size_t remaining = payload_size - 1;
  
  std::vector<uint8_t> combined_nalu;
  
  // 提取所有 NAL 单元
  while (remaining >= 2) {
    // 读取 NAL 单元大小（大端序）
    uint16_t nalu_size = (p[0] << 8) | p[1];
    p += 2;
    remaining -= 2;
    
    if (remaining < nalu_size) {
      spdlog::warn("H264RtpDepacketizer: STAP-A NAL unit size exceeds remaining data");
      return std::nullopt;
    }
    
    // 添加起始码
    combined_nalu.push_back(0x00);
    combined_nalu.push_back(0x00);
    combined_nalu.push_back(0x00);
    combined_nalu.push_back(0x01);
    
    // 添加 NAL 单元数据
    combined_nalu.insert(combined_nalu.end(), p, p + nalu_size);
    
    p += nalu_size;
    remaining -= nalu_size;
  }

  if (combined_nalu.empty()) {
    spdlog::warn("H264RtpDepacketizer: STAP-A no NAL units extracted");
    return std::nullopt;
  }

  // 创建 AVPacket
  AVPacket av_packet;
  memset(&av_packet, 0, sizeof(av_packet));
  
  int ret = av_new_packet(&av_packet, combined_nalu.size());
  if (ret < 0) {
    spdlog::error("H264RtpDepacketizer: Failed to allocate AVPacket buffer");
    return std::nullopt;
  }

  memcpy(av_packet.data, combined_nalu.data(), combined_nalu.size());
  av_packet.size = combined_nalu.size();

  // 转换时间戳
  int64_t timestamp_ms = (int64_t)((double)timestamp / clock_rate_ * 1000);
  av_packet.pts = timestamp_ms;
  av_packet.dts = timestamp_ms;

  // 检查第一个 NAL 单元是否为关键帧
  if (combined_nalu.size() > 4) {
    uint8_t first_nalu_type = combined_nalu[4] & kNalTypeMask;
    if (first_nalu_type == 5) {  // IDR 帧
      av_packet.flags |= AV_PKT_FLAG_KEY;
    }
  }

  // 创建 MediaPacket
  auto media_packet = MediaPacketPool::GetInstance().Acquire(&av_packet);
  media_packet->PacketType(MediaPacket::Type::kVideo);

  av_packet_unref(&av_packet);

  // 通知观察者
  if (observer_) {
    observer_->OnMediaPacketDepacketized(media_packet);
  }

  return media_packet;
}

void H264RtpDepacketizer::CleanupTimeoutFragments() {
  int64_t current_time = TimeMillis();
  auto it = fu_a_queue_.begin();
  while (it != fu_a_queue_.end()) {
    if (current_time - it->last_update_time > kFragmentTimeoutMs) {
      spdlog::warn("[W2R_DEBUG] H264RtpDepacketizer: Cleaning up timeout fragment, timestamp: {}, extend_seq: {}", 
                   it->timestamp, it->extend_seq);
      it = fu_a_queue_.erase(it);
    } else {
      ++it;
    }
  }
}

bool H264RtpDepacketizer::CheckExtendSeq(int64_t extend_seq) {
  if (!init_flag_) {
    init_flag_ = true;
    last_extend_seq_ = extend_seq;
    return true;
  }
  
  // 检查序列号是否连续（参考 cpp_media_server）
  if ((last_extend_seq_ + 1) != extend_seq) {
    return false;
  }

    return true;
  }
  
int64_t H264RtpDepacketizer::CalculateExtendSeq(uint16_t seq_num) {
  // 扩展序列号计算（参考 JitterBuffer 的逻辑）
  static uint32_t cycles = 0;
  static uint16_t last_seq = 0;
  static bool first_calc = true;
  
  if (first_calc) {
    last_seq = seq_num;
    first_calc = false;
    return seq_num;
  }
  
  // 检查序列号回绕（参考 JitterBuffer::UpdateSeq）
  int16_t diff = seq_num - last_seq;
  if (diff < 0) {
    // 序列号减小，可能是回绕
    if (diff < -32768) {
      // 序列号向前回绕（从 65535 跳到 0）
      cycles++;
    }
  }
  
  last_seq = seq_num;
  return (int64_t)cycles * RTP_SEQ_MOD + seq_num;
}

std::optional<MediaPacket::Pointer> H264RtpDepacketizer::ReassembleFuA() {
  if (fu_a_queue_.empty()) {
    return std::nullopt;
  }

  // 检查是否有起始包
  bool has_start = false;
  for (const auto& frag : fu_a_queue_) {
    if (frag.has_start) {
      has_start = true;
      break;
    }
  }

  if (!has_start) {
    spdlog::warn("[W2R_DEBUG] H264RtpDepacketizer::ReassembleFuA: No start fragment found");
    fu_a_queue_.clear();
    return std::nullopt;
  }

  // 找到起始包，获取 NAL type 和 F/NRI 位
  uint8_t nalu_type = 0;
  uint8_t f = 0;
  uint8_t nri = 0;
  uint32_t timestamp = 0;
  size_t total_size = 0;

  for (const auto& frag : fu_a_queue_) {
    if (frag.has_start) {
      nalu_type = frag.nalu_type;
      f = frag.f;
      nri = frag.nri;
      timestamp = frag.timestamp;
    }
    total_size += frag.data.size();
  }

  // 重建完整的 NAL 单元
  std::vector<uint8_t> nalu_data;
  nalu_data.reserve(total_size + 5);
  
  // 添加起始码
  nalu_data.push_back(0x00);
  nalu_data.push_back(0x00);
  nalu_data.push_back(0x00);
  nalu_data.push_back(0x01);
  
  // 重建 NAL 单元头：F(1) + NRI(2) + Type(5)
  uint8_t nalu_header = f | nri | nalu_type;
  nalu_data.push_back(nalu_header);
  
  // 按顺序添加所有分片数据
  for (const auto& frag : fu_a_queue_) {
    nalu_data.insert(nalu_data.end(), frag.data.begin(), frag.data.end());
  }

  // 创建 AVPacket
  AVPacket av_packet;
  memset(&av_packet, 0, sizeof(av_packet));
  
  int ret = av_new_packet(&av_packet, nalu_data.size());
  if (ret < 0) {
    spdlog::error("[W2R_DEBUG] H264RtpDepacketizer::ReassembleFuA: Failed to allocate AVPacket buffer");
    fu_a_queue_.clear();
    return std::nullopt;
  }

  memcpy(av_packet.data, nalu_data.data(), nalu_data.size());
  av_packet.size = nalu_data.size();

  // 转换时间戳
  int64_t timestamp_ms = (int64_t)((double)timestamp / clock_rate_ * 1000);
  av_packet.pts = timestamp_ms;
  av_packet.dts = timestamp_ms;

  // 检查是否为关键帧
  bool is_key = (nalu_type == 5);  // IDR 帧
  if (is_key) {
    av_packet.flags |= AV_PKT_FLAG_KEY;
    spdlog::debug("[W2R_DEBUG] H264RtpDepacketizer::ReassembleFuA: IDR frame detected");
  }

  // 创建 MediaPacket
  auto media_packet = MediaPacketPool::GetInstance().Acquire(&av_packet);
  media_packet->PacketType(MediaPacket::Type::kVideo);

  spdlog::debug("[W2R_DEBUG] H264RtpDepacketizer::ReassembleFuA: Created MediaPacket, size: {}, timestamp: {}, is_key: {}, fragments: {}", 
                nalu_data.size(), timestamp_ms, is_key, fu_a_queue_.size());

  av_packet_unref(&av_packet);

  // 清空队列
  fu_a_queue_.clear();

  // 通知观察者
  if (observer_) {
    observer_->OnMediaPacketDepacketized(media_packet);
  }

  return media_packet;
}

void H264RtpDepacketizer::OnTimerTimeout() {
  // 定期清理超时的分片
  CleanupTimeoutFragments();
  
  // 重新启动定时器
  if (cleanup_timer_) {
    cleanup_timer_->AsyncWait(kCleanupIntervalMs);
  }
}

OpusRtpDepacketizer::OpusRtpDepacketizer(uint32_t clock_rate, Observer* observer)
    : RtpDepacketizer(clock_rate, observer) {}

OpusRtpDepacketizer::~OpusRtpDepacketizer() {}

std::optional<MediaPacket::Pointer> OpusRtpDepacketizer::Depacketize(RtpPacket* rtp_packet) {
  if (!rtp_packet) {
    return std::nullopt;
  }

  // 计算 RTP payload 的位置和大小
  uint32_t header_offset = rtp_packet->GetHeaderOffset();
  uint32_t total_size = rtp_packet->Size();
  
  if (total_size <= header_offset) {
    spdlog::warn("[W2R_DEBUG] OpusRtpDepacketizer: RTP packet too small");
    return std::nullopt;
  }

  uint32_t payload_size = total_size - header_offset;
  const uint8_t* payload = rtp_packet->Data() + header_offset;
  
  uint32_t rtp_timestamp = rtp_packet->GetTimestamp();
  uint16_t seq_num = rtp_packet->GetSequenceNumber();
  spdlog::debug("[W2R_DEBUG] OpusRtpDepacketizer: Depacketizing, seq: {}, timestamp: {}, payload_size: {}", 
                seq_num, rtp_timestamp, payload_size);

  // 创建 AVPacket 并分配数据缓冲区
  AVPacket av_packet;
  memset(&av_packet, 0, sizeof(av_packet));
  
  int ret = av_new_packet(&av_packet, payload_size);
  if (ret < 0) {
    spdlog::error("OpusRtpDepacketizer: Failed to allocate AVPacket buffer");
    return std::nullopt;
  }

  // 复制 RTP payload 到 AVPacket
  memcpy(av_packet.data, payload, payload_size);
  av_packet.size = payload_size;

  // 转换时间戳：RTP timestamp (clock_rate Hz) → 毫秒
  int64_t timestamp_ms = (int64_t)((double)rtp_timestamp / clock_rate_ * 1000);
  av_packet.pts = timestamp_ms;
  av_packet.dts = timestamp_ms;

  // 使用 MediaPacketPool 创建 MediaPacket
  auto media_packet = MediaPacketPool::GetInstance().Acquire(&av_packet);
  media_packet->PacketType(MediaPacket::Type::kAudio);

  spdlog::debug("[W2R_DEBUG] OpusRtpDepacketizer: Created MediaPacket, size: {}, timestamp: {}", 
                payload_size, timestamp_ms);

  // 清理临时 AVPacket
  av_packet_unref(&av_packet);

  // 通知观察者
  if (observer_) {
    observer_->OnMediaPacketDepacketized(media_packet);
  }

  return media_packet;
}

