#include "rtmp_pusher.h"

#include <cstring>
#include <cstdio>
#include "spdlog/spdlog.h"
#include "utils.h"

namespace {
bool ShouldDropNal(uint8_t nal_type) {
  if (nal_type == 7 || nal_type == 8) {
    return true;  // SPS/PPS 只应出现在序列头
  }
  if (nal_type == 0 || nal_type == 2 || nal_type == 3 || nal_type == 4) {
    return true;  // 数据分区或保留类型
  }
  if (nal_type > 23 && nal_type != 24 && nal_type != 28) {
    return true;  // 过滤未使用类型
  }
  return false;
}

std::vector<uint8_t> FilterAvccNalus(const std::vector<uint8_t>& avcc) {
  std::vector<uint8_t> filtered;
  size_t pos = 0;

  while (pos + 4 <= avcc.size()) {
    uint32_t nalu_size = (static_cast<uint32_t>(avcc[pos]) << 24) |
                         (static_cast<uint32_t>(avcc[pos + 1]) << 16) |
                         (static_cast<uint32_t>(avcc[pos + 2]) << 8) |
                         static_cast<uint32_t>(avcc[pos + 3]);

    if (nalu_size == 0 || pos + 4 + nalu_size > avcc.size()) {
      break;
    }

    uint8_t nal_type = (pos + 4 < avcc.size()) ? (avcc[pos + 4] & 0x1F) : 0;
    if (!ShouldDropNal(nal_type)) {
      filtered.insert(filtered.end(), avcc.begin() + pos, avcc.begin() + pos + 4 + nalu_size);
    }

    pos += 4 + nalu_size;
  }

  return filtered;
}
}  // namespace

RtmpPusher::RtmpPusher() : rtmp_(nullptr) {}

RtmpPusher::~RtmpPusher() {
  Cleanup();
}

bool RtmpPusher::Open(std::string_view url) {
  if (url.size() < 7 || url.substr(0, 7) != "rtmp://") {
    spdlog::error("RtmpPusher: Invalid RTMP URL: {}", url);
    return false;
  }

  url_ = std::string(url);
  spdlog::info("RtmpPusher: Opened RTMP URL: {}", url_);
  return true;
}

void RtmpPusher::Start() {
  if (pushing_.exchange(true)) {
    spdlog::warn("RtmpPusher: Already pushing to {}", url_);
    return;
  }

  // 重置连接状态
  connection_broken_.store(false);
  flv_header_sent_ = false;
  sps_pps_sent_ = false;

  if (url_.empty()) {
    spdlog::error("RtmpPusher: URL not set, call Open() first");
    pushing_ = false;
    return;
  }

  spdlog::info("RtmpPusher: Starting push to {}", url_);

  // 【使用 librtmp】初始化 RTMP 连接
  rtmp_ = RTMP_Alloc();
  if (!rtmp_) {
    spdlog::error("RtmpPusher: Failed to allocate RTMP");
    pushing_ = false;
    return;
  }

  RTMP_Init(rtmp_);

  // 设置 RTMP URL
  if (!RTMP_SetupURL(rtmp_, const_cast<char*>(url_.c_str()))) {
    spdlog::error("RtmpPusher: Failed to setup RTMP URL");
    RTMP_Free(rtmp_);
    rtmp_ = nullptr;
    pushing_ = false;
    return;
  }

  // 启用写入模式（推流）
  RTMP_EnableWrite(rtmp_);

  // 连接 RTMP 服务器
  if (!RTMP_Connect(rtmp_, nullptr)) {
    spdlog::error("RtmpPusher: Failed to connect RTMP server");
    RTMP_Free(rtmp_);
    rtmp_ = nullptr;
    pushing_ = false;
    return;
  }

  // 连接流
  if (!RTMP_ConnectStream(rtmp_, 0)) {
    spdlog::error("RtmpPusher: Failed to connect RTMP stream");
    RTMP_Close(rtmp_);
    RTMP_Free(rtmp_);
    rtmp_ = nullptr;
    pushing_ = false;
    return;
  }

  spdlog::info("RtmpPusher: RTMP connected successfully");

  // 初始化 Opus 转 AAC 转码器
  opus_to_aac_transcoder_ = std::make_unique<OpusToAacTranscoder>();
  if (!opus_to_aac_transcoder_->Initialize(48000, 2, 44100, 2, 128000)) {
    spdlog::error("RtmpPusher: Failed to initialize Opus to AAC transcoder");
    RTMP_Close(rtmp_);
    RTMP_Free(rtmp_);
    rtmp_ = nullptr;
    pushing_ = false;
    return;
  }

  // 重置状态
  first_video_packet_ = true;
  first_audio_packet_ = true;
  video_rtp_timestamp_base_ = -1;
  video_dts_base_ = -1;
  video_last_rtp_timestamp_ = -1;
  video_last_dts_ = -1;
  audio_rtp_timestamp_base_ = -1;
  audio_dts_base_ = -1;
  audio_last_rtp_timestamp_ = -1;
  audio_last_dts_ = -1;

  spdlog::info("RtmpPusher: Started pushing to {}", url_);
}

void RtmpPusher::Stop() {
  if (!pushing_.exchange(false)) {
    return;
  }

  // 【关键修复】推送剩余的缓存 access unit
  if (cached_access_unit_) {
    if (!PushCachedAccessUnit()) {
      spdlog::warn("[W2R_DEBUG] RtmpPusher::Stop: Failed to push cached access unit");
    }
    cached_access_unit_.reset();
  }

  // 【使用 librtmp】关闭 RTMP 连接
  if (rtmp_) {
    RTMP_Close(rtmp_);
    RTMP_Free(rtmp_);
    rtmp_ = nullptr;
  }

  spdlog::info("RtmpPusher: Stopped pushing to {}", url_);
}

const std::string& RtmpPusher::Url() const {
  return url_;
}

bool RtmpPusher::IsPushing() const {
  return pushing_.load();
}

void RtmpPusher::OnRtpMediaPacket(MediaPacket::Pointer packet) {
  if (!pushing_.load() || !packet) {
    spdlog::warn("[W2R_DEBUG] RtmpPusher::OnRtpMediaPacket: Not pushing or null packet");
    return;
  }

  // 日志已优化：只在首次包时记录，其他情况使用 debug 级别
  static uint32_t media_packet_count = 0;
  media_packet_count++;
  if (media_packet_count == 1) {
    bool is_video = (packet->PacketType() == MediaPacket::Type::kVideo);
    spdlog::info("RtmpPusher: First {} packet received", is_video ? "video" : "audio");
  }

  if (packet->PacketType() == MediaPacket::Type::kVideo) {
    EncodeAndPushVideo(packet);
  } else if (packet->PacketType() == MediaPacket::Type::kAudio) {
    EncodeAndPushAudio(packet);
  }
}

// InitVideoCodec 和 InitAudioCodec 已移除（使用 librtmp，不需要 FFmpeg codec）

bool RtmpPusher::EncodeAndPushVideo(MediaPacket::Pointer packet) {
  if (!packet || !rtmp_ || !pushing_.load()) {
    spdlog::warn("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: Invalid state");
    return false;
  }

  // 检查连接是否已断开
  if (connection_broken_.load() || !pushing_.load()) {
    static uint32_t skip_count = 0;
    skip_count++;
    if (skip_count == 1 || skip_count % 100 == 0) {
      spdlog::warn("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: Connection broken or not pushing, skipping packet #{}", skip_count);
    }
    return false;
  }

  // 提取 SPS/PPS（如果存在）
  ExtractSpsPps(packet);
  
  // 发送 SPS/PPS 序列头（如果已提取但未发送）
  if (!sps_pps_sent_ && has_sps_ && has_pps_) {
    if (!SendSpsPpsSequenceHeader()) {
      spdlog::error("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: Failed to send SPS/PPS sequence header");
      // 【修复】发送失败时不要阻塞后续包处理，继续处理视频包
      // return false;
    }
  }

  // 【修复】移除阻塞逻辑：如果 SPS/PPS 未发送，不要跳过该包
  // 相反，应该继续处理包，让播放器能够显示可用的帧
  // 注释掉下面的跳过逻辑
  /*
  if (!sps_pps_sent_) {
    static uint32_t skipped_count = 0;
    skipped_count++;
    if (skipped_count == 1 || skipped_count % 100 == 0) {
      spdlog::warn("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: SPS/PPS not sent yet, skipping packet #{} (has_sps: {}, has_pps: {})", 
                   skipped_count, has_sps_, has_pps_);
    }
    return false;
  }
  */
  
  // 【修复】移除提前过滤 SPS/PPS 的逻辑
  // 让 ConvertAnnexBToAvcc 处理所有 NAL unit，包括 SPS/PPS
  // 在 FLV 打包时再过滤 SPS/PPS
  /*
  // 提前过滤 SPS/PPS 包（在转换之前）
  const uint8_t* src_data = packet->Data();
  size_t src_size = packet->Size();
  if (src_size >= 5) {
    size_t nalu_start = 0;
    if (src_size >= 4 && src_data[0] == 0x00 && src_data[1] == 0x00 && 
        src_data[2] == 0x00 && src_data[3] == 0x01) {
      nalu_start = 4;
    } else if (src_size >= 3 && src_data[0] == 0x00 && src_data[1] == 0x00 && 
               src_data[2] == 0x01) {
      nalu_start = 3;
    }
    
    if (nalu_start > 0 && nalu_start < src_size) {
      uint8_t nal_type = src_data[nalu_start] & 0x1F;
      if (nal_type == 7 || nal_type == 8) {
        return true;  // SPS/PPS 已处理，跳过
      }
    }
  }
  */

  // 日志已优化：只在首次包时记录
  static uint32_t video_push_count = 0;
  video_push_count++;
  bool is_key = packet->IsKey();
  if (video_push_count == 1) {
    spdlog::info("RtmpPusher: First video packet processed, timestamp: {}", packet->TimestampMillis());
  }

  // 时间戳处理（参考 cpp_media_server）
  int64_t timestamp_ms = packet->TimestampMillis();
  
  // 获取数据指针和大小
  const uint8_t* src_data = packet->Data();
  size_t src_size = packet->Size();
  
  // 【参考 cpp_media_server】改进的 DTS 处理逻辑
  int64_t relative_timestamp_ms = 0;
  const int64_t DTS_JUMP_MAX = 30 * 1000;  // 30 秒
  
  if (video_rtp_timestamp_base_ < 0) {
    // 初始化：设置 RTP 时间戳基准和输出 DTS 基准
    video_rtp_timestamp_base_ = timestamp_ms;
    video_dts_base_ = 0;
    video_last_rtp_timestamp_ = timestamp_ms;
    video_last_dts_ = 0;
    relative_timestamp_ms = 0;
    
    if (first_video_packet_) {
      first_video_packet_ = false;
      spdlog::info("RtmpPusher: Video timestamp initialized, rtp_base: {}", timestamp_ms);
    }
  } else {
    // 已初始化：处理时间戳
    if (timestamp_ms > video_last_rtp_timestamp_) {
      // RTP 时间戳递增
      int64_t diff_t = timestamp_ms - video_last_rtp_timestamp_;
      video_last_rtp_timestamp_ = timestamp_ms;
      
      if (diff_t < DTS_JUMP_MAX) {
        // 正常递增：计算增量并加到 base 上
        int64_t rtp_increment = timestamp_ms - video_rtp_timestamp_base_;
        relative_timestamp_ms = video_dts_base_ + rtp_increment;
        video_last_dts_ = relative_timestamp_ms;
      } else {
        // 跳跃太大：重置 base，使用上一个包的 DTS
        spdlog::warn("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: RTP timestamp jump too large: {} ms", diff_t);
        video_dts_base_ = video_last_dts_;
        video_rtp_timestamp_base_ = timestamp_ms;
        relative_timestamp_ms = video_last_dts_;
      }
    } else if (timestamp_ms == video_last_rtp_timestamp_) {
      // RTP 时间戳相同（屏幕共享等场景）：强制递增 DTS
      video_last_rtp_timestamp_ = timestamp_ms;
      relative_timestamp_ms = video_last_dts_ + 1;
      spdlog::debug("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: RTP timestamp same, forcing DTS increment: {} -> {}", 
                   video_last_dts_, relative_timestamp_ms);
      video_last_dts_ = relative_timestamp_ms;
    } else {
      // RTP 时间戳回退
      int64_t diff_t = video_last_rtp_timestamp_ - timestamp_ms;
      video_last_rtp_timestamp_ = timestamp_ms;
      
      if (diff_t > (300 * 1000)) {
        // 回退太多（> 300 秒）：重置 base
        spdlog::warn("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: RTP timestamp reverse too large: {} ms", diff_t);
        video_dts_base_ = video_last_dts_;
        video_rtp_timestamp_base_ = timestamp_ms;
        relative_timestamp_ms = video_last_dts_;
      } else {
        // 回退一点：使用上一个包的 DTS
        spdlog::debug("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: RTP timestamp reverse a little: {} ms", diff_t);
        relative_timestamp_ms = video_last_dts_;
      }
    }
    
    // 确保 DTS 严格递增（至少递增 1）
    if (relative_timestamp_ms <= video_last_dts_) {
      relative_timestamp_ms = video_last_dts_ + 1;
      spdlog::debug("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: DTS adjusted to ensure increment: {}", relative_timestamp_ms);
    }
    video_last_dts_ = relative_timestamp_ms;
  }
  
  // Annex-B → AVCC 转换
  std::vector<uint8_t> avcc_data = ConvertAnnexBToAvcc(src_data, src_size);
  if (avcc_data.empty()) {
    spdlog::warn("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: ConvertAnnexBToAvcc returned empty data, packet size: {}", src_size);
    return false;
  }

  auto filtered_data = FilterAvccNalus(avcc_data);
  if (filtered_data.empty()) {
    spdlog::debug("[W2R_DEBUG] RtmpPusher::EncodeAndPushVideo: Packet carried only SPS/PPS or invalid NALs, nothing to push");
    return true;
  }

  auto flush_cached_unit = [this]() -> bool {
    if (!cached_access_unit_) {
      return true;
    }
    if (!PushCachedAccessUnit()) {
      return false;
    }
    cached_access_unit_.reset();
    return true;
  };

  if (cached_access_unit_ && cached_access_unit_->rtp_timestamp_ms != timestamp_ms) {
    if (!flush_cached_unit()) {
      return false;
    }
  }

  if (!cached_access_unit_) {
    cached_access_unit_ = std::make_unique<AccessUnitCache>();
    cached_access_unit_->timestamp_ms = relative_timestamp_ms;
    cached_access_unit_->rtp_timestamp_ms = timestamp_ms;
    cached_access_unit_->is_key = is_key;
    cached_access_unit_->nalu_count = 0;
    cached_access_unit_->first_packet_time_ms = TimeMillis();
  } else {
    cached_access_unit_->is_key = cached_access_unit_->is_key || is_key;
  }

  cached_access_unit_->avcc_data.insert(cached_access_unit_->avcc_data.end(),
                                        filtered_data.begin(), filtered_data.end());
  cached_access_unit_->nalu_count++;

  // Access unit 缓存开始日志改为 debug
  if (cached_access_unit_->nalu_count == 1) {
    spdlog::debug("RtmpPusher: Start caching access unit (ts: {}, key: {})",
                  relative_timestamp_ms, is_key);
  }

  return true;
}

bool RtmpPusher::EncodeAndPushAudio(MediaPacket::Pointer packet) {
  if (!packet || !rtmp_ || !pushing_.load() || !opus_to_aac_transcoder_) {
    spdlog::warn("[W2R_DEBUG] RtmpPusher::EncodeAndPushAudio: Invalid state");
    return false;
  }

  // 检查连接是否已断开
  if (connection_broken_.load() || !pushing_.load()) {
    return false;
  }

  // Opus 转 AAC
  auto aac_packet = opus_to_aac_transcoder_->Transcode(packet);
  if (!aac_packet) {
    // 转码可能返回空（缓冲中），这是正常的
    return true;
  }

  // 时间戳处理
  int64_t timestamp_ms = aac_packet->TimestampMillis();
  uint32_t relative_timestamp_ms = 0;
  
  if (audio_rtp_timestamp_base_ < 0) {
    audio_rtp_timestamp_base_ = timestamp_ms;
    audio_dts_base_ = 0;
    audio_last_rtp_timestamp_ = timestamp_ms;
    audio_last_dts_ = 0;
    relative_timestamp_ms = 0;
    
    if (first_audio_packet_) {
      first_audio_packet_ = false;
    }
  } else {
    int64_t diff = timestamp_ms - audio_last_rtp_timestamp_;
    audio_last_rtp_timestamp_ = timestamp_ms;
    
    if (diff >= 0 && diff < 10000) {
      int64_t rtp_increment = timestamp_ms - audio_rtp_timestamp_base_;
      relative_timestamp_ms = audio_dts_base_ + rtp_increment;
    } else {
      relative_timestamp_ms = audio_last_dts_;
    }
    
    if (relative_timestamp_ms <= audio_last_dts_) {
      relative_timestamp_ms = audio_last_dts_ + 1;
    }
    audio_last_dts_ = relative_timestamp_ms;
  }

  // 准备 AAC 数据
  std::vector<uint8_t> aac_data(aac_packet->Data(), aac_packet->Data() + aac_packet->Size());
  
  FlvMuxer::AddFlvAudioHeader(aac_data, false);
  
  RTMPPacket rtmp_packet;
  RTMPPacket_Reset(&rtmp_packet);
  RTMPPacket_Alloc(&rtmp_packet, aac_data.size());
  rtmp_packet.m_nChannel = 0x04;
  rtmp_packet.m_headerType = RTMP_PACKET_SIZE_LARGE;
  rtmp_packet.m_packetType = RTMP_PACKET_TYPE_AUDIO;
  rtmp_packet.m_nTimeStamp = relative_timestamp_ms;
  rtmp_packet.m_hasAbsTimestamp = 0;
  rtmp_packet.m_nBodySize = aac_data.size();
  memcpy(rtmp_packet.m_body, aac_data.data(), aac_data.size());
  
  int ret = RTMP_SendPacket(rtmp_, &rtmp_packet, 0);
  RTMPPacket_Free(&rtmp_packet);
  if (ret <= 0) {
    spdlog::error("[W2R_DEBUG] RtmpPusher::EncodeAndPushAudio: RTMP_Write failed: {}", ret);
    connection_broken_.store(true);
    pushing_.store(false);
    return false;
  }

  return true;
}

// 【使用 librtmp】辅助函数实现

std::vector<uint8_t> RtmpPusher::ConvertAnnexBToAvcc(const uint8_t* data, size_t size) {
  std::vector<uint8_t> avcc_data;
  avcc_data.reserve(size);
  
  size_t pos = 0;
  size_t nalu_count = 0;
  
  while (pos < size) {
    // 查找起始码
    size_t nalu_start = 0;
    if (pos + 4 <= size && data[pos] == 0x00 && data[pos + 1] == 0x00 && 
        data[pos + 2] == 0x00 && data[pos + 3] == 0x01) {
      nalu_start = pos + 4;
    } else if (pos + 3 <= size && data[pos] == 0x00 && data[pos + 1] == 0x00 && 
               data[pos + 2] == 0x01) {
      if (pos == 0 || data[pos - 1] != 0x00) {
        nalu_start = pos + 3;
      } else {
        pos++;
        continue;
      }
    } else {
      pos++;
      continue;
    }
    
    // 查找下一个起始码
    size_t nalu_end = size;
    for (size_t i = nalu_start; i < size; i++) {
      if (i + 4 <= size && data[i] == 0x00 && data[i + 1] == 0x00 && 
          data[i + 2] == 0x00 && data[i + 3] == 0x01) {
        nalu_end = i;
        break;
      }
      if (i + 3 <= size && data[i] == 0x00 && data[i + 1] == 0x00 && 
          data[i + 2] == 0x01) {
        if (i == 0 || data[i - 1] != 0x00) {
          nalu_end = i;
          break;
        }
      }
    }
    
    size_t nalu_size = nalu_end - nalu_start;
    if (nalu_size == 0) {
      pos = nalu_start;
      continue;
    }
    
    // 检查 NAL type
    if (nalu_size > 0) {
      uint8_t nal_type = data[nalu_start] & 0x1F;
      // 【修复】不要在这里过滤 SPS/PPS，让 FLV 打包时处理
      // 跳过无效类型（但保留 SPS/PPS）
      if (nal_type == 0 || nal_type == 2 || nal_type == 3 || nal_type == 4) {
        pos = nalu_end;
        continue;
      }
      if (nal_type > 23 && nal_type != 24 && nal_type != 28) {
        pos = nalu_end;
        continue;
      }
    }
    
    // 添加长度前缀（4 字节，big-endian）
    avcc_data.push_back((nalu_size >> 24) & 0xFF);
    avcc_data.push_back((nalu_size >> 16) & 0xFF);
    avcc_data.push_back((nalu_size >> 8) & 0xFF);
    avcc_data.push_back(nalu_size & 0xFF);
    
    // 添加 NAL unit 数据
    avcc_data.insert(avcc_data.end(), data + nalu_start, data + nalu_end);
    
    nalu_count++;
    pos = nalu_end;
  }
  
  spdlog::debug("[W2R_DEBUG] RtmpPusher::ConvertAnnexBToAvcc: Converted {} NAL units, input size: {}, output size: {}", 
                nalu_count, size, avcc_data.size());
  return avcc_data;
}

bool RtmpPusher::ExtractSpsPps(MediaPacket::Pointer packet) {
  if (!packet || packet->Size() < 5) {
    return false;
  }

  const uint8_t* data = packet->Data();
  size_t size = packet->Size();
  size_t pos = 0;
  bool found_sps = false;
  bool found_pps = false;

  while (pos + 4 < size) {
    // 检查起始码 0x00000001
    if (data[pos] != 0x00 || data[pos + 1] != 0x00 || 
        data[pos + 2] != 0x00 || data[pos + 3] != 0x01) {
      pos++;
      continue;
    }

    if (pos + 4 >= size) {
      break;
    }
    uint8_t nal_type = data[pos + 4] & 0x1F;

    // 查找下一个起始码
    size_t nalu_start = pos + 4;
    size_t nalu_end = size;
    
    for (size_t i = pos + 5; i + 3 < size; i++) {
      if (data[i] == 0x00 && data[i + 1] == 0x00 && 
          data[i + 2] == 0x00 && data[i + 3] == 0x01) {
        nalu_end = i;
        break;
      }
    }

    size_t nalu_size = nalu_end - nalu_start;

    // SPS (nal_type = 7)
    if (nal_type == 7 && !has_sps_ && nalu_size > 0) {
      sps_data_.assign(data + nalu_start, data + nalu_end);
      has_sps_ = true;
      found_sps = true;
      spdlog::debug("RtmpPusher: SPS extracted, size: {}", sps_data_.size());
    }

    // PPS (nal_type = 8)
    if (nal_type == 8 && !has_pps_ && nalu_size > 0) {
      pps_data_.assign(data + nalu_start, data + nalu_end);
      has_pps_ = true;
      found_pps = true;
      spdlog::info("[W2R_DEBUG] RtmpPusher::ExtractSpsPps: PPS extracted, size: {}", pps_data_.size());
    }

    if (nalu_end >= size) {
      break;
    }
    pos = nalu_end;
  }

  return found_sps || found_pps;
}

std::vector<uint8_t> RtmpPusher::GenerateH264Extradata() {
  if (!has_sps_ || !has_pps_ || sps_data_.size() < 4) {
    return std::vector<uint8_t>();
  }

  std::vector<uint8_t> extradata;
  extradata.reserve(11 + sps_data_.size() + pps_data_.size());

  // AVCC header
  extradata.push_back(0x01);  // configurationVersion
  extradata.push_back(sps_data_[1]);  // AVCProfileIndication
  extradata.push_back(sps_data_[2]);  // profile_compatibility
  extradata.push_back(sps_data_[3]);  // AVCLevelIndication
  extradata.push_back(0xFF);  // lengthSizeMinusOne (4 bytes)

  // SPS
  extradata.push_back(0xE1);  // numOfSequenceParameterSets (1)
  extradata.push_back((sps_data_.size() >> 8) & 0xFF);
  extradata.push_back(sps_data_.size() & 0xFF);
  extradata.insert(extradata.end(), sps_data_.begin(), sps_data_.end());

  // PPS
  extradata.push_back(0x01);  // numOfPictureParameterSets
  extradata.push_back((pps_data_.size() >> 8) & 0xFF);
  extradata.push_back(pps_data_.size() & 0xFF);
  extradata.insert(extradata.end(), pps_data_.begin(), pps_data_.end());

  return extradata;
}

bool RtmpPusher::SendSpsPpsSequenceHeader() {
  if (!rtmp_ || !has_sps_ || !has_pps_) {
    return false;
  }

  std::vector<uint8_t> extradata = GenerateH264Extradata();
  if (extradata.empty()) {
    return false;
  }

  FlvMuxer::AddFlvVideoHeader(extradata, true, true, 0, 0);
  
  RTMPPacket rtmp_packet;
  RTMPPacket_Reset(&rtmp_packet);
  RTMPPacket_Alloc(&rtmp_packet, extradata.size());
  rtmp_packet.m_nChannel = 0x06;
  rtmp_packet.m_headerType = RTMP_PACKET_SIZE_LARGE;
  rtmp_packet.m_packetType = RTMP_PACKET_TYPE_VIDEO;
  rtmp_packet.m_nTimeStamp = 0;
  rtmp_packet.m_hasAbsTimestamp = 0;
  rtmp_packet.m_nBodySize = extradata.size();
  memcpy(rtmp_packet.m_body, extradata.data(), extradata.size());
  
  int ret = RTMP_SendPacket(rtmp_, &rtmp_packet, 0);
  RTMPPacket_Free(&rtmp_packet);
  if (ret <= 0) {
    spdlog::error("[W2R_DEBUG] RtmpPusher::SendSpsPpsSequenceHeader: RTMP_Write failed: {}", ret);
    return false;
  }

  sps_pps_sent_ = true;
  spdlog::info("[W2R_DEBUG] RtmpPusher::SendSpsPpsSequenceHeader: SPS/PPS sequence header sent successfully");
  return true;
}

bool RtmpPusher::PushCachedAccessUnit() {
  if (!cached_access_unit_ || cached_access_unit_->avcc_data.empty()) {
    return true;  // 没有缓存，返回成功
  }

  if (!rtmp_ || !pushing_.load()) {
    spdlog::warn("[W2R_DEBUG] RtmpPusher::PushCachedAccessUnit: Invalid state");
    return false;
  }

  auto filtered_avcc_data = FilterAvccNalus(cached_access_unit_->avcc_data);
  if (filtered_avcc_data.empty()) {
    return true;  // 没有有效数据，返回成功
  }

  // 关键帧推送保留日志，非关键帧改为 debug
  if (cached_access_unit_->is_key) {
    spdlog::debug("RtmpPusher: Flushing keyframe AU, ts={}, nalus={}",
                  cached_access_unit_->timestamp_ms, cached_access_unit_->nalu_count);
  }

  FlvMuxer::AddFlvVideoHeader(filtered_avcc_data, cached_access_unit_->is_key, false, 
                              cached_access_unit_->timestamp_ms, cached_access_unit_->timestamp_ms);
  
  RTMPPacket rtmp_packet;
  RTMPPacket_Reset(&rtmp_packet);
  RTMPPacket_Alloc(&rtmp_packet, filtered_avcc_data.size());
  rtmp_packet.m_nChannel = 0x06;
  rtmp_packet.m_headerType = RTMP_PACKET_SIZE_LARGE;
  rtmp_packet.m_packetType = RTMP_PACKET_TYPE_VIDEO;
  rtmp_packet.m_nTimeStamp = cached_access_unit_->timestamp_ms;
  rtmp_packet.m_hasAbsTimestamp = 0;
  rtmp_packet.m_nBodySize = filtered_avcc_data.size();
  memcpy(rtmp_packet.m_body, filtered_avcc_data.data(), filtered_avcc_data.size());
  
  int ret = RTMP_SendPacket(rtmp_, &rtmp_packet, 0);
  RTMPPacket_Free(&rtmp_packet);
  if (ret <= 0) {
    spdlog::error("[W2R_DEBUG] RtmpPusher::PushCachedAccessUnit: RTMP_Write failed: {}", ret);
    connection_broken_.store(true);
    pushing_.store(false);
    return false;
  }

  return true;
}

// ExtractAndSetExtradata 和 SetH264Extradata 已移除（已被 ExtractSpsPps 和 GenerateH264Extradata 替代）
// WriteHeaderIfReady 已移除（已被 SendSpsPpsSequenceHeader 替代）

void RtmpPusher::Cleanup() {
  opus_to_aac_transcoder_.reset();
  
  // 【使用 librtmp】清理 RTMP 连接
  if (rtmp_) {
    RTMP_Close(rtmp_);
    RTMP_Free(rtmp_);
    rtmp_ = nullptr;
  }
  
  // 清理缓存
  cached_access_unit_.reset();
  sps_data_.clear();
  pps_data_.clear();
  has_sps_ = false;
  has_pps_ = false;
  sps_pps_sent_ = false;
  first_video_packet_ = true;
  first_audio_packet_ = true;
}

// WriteHeaderIfReady 已移除（已被 SendSpsPpsSequenceHeader 替代）
