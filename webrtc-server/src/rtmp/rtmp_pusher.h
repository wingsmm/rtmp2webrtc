#pragma once

#include <string>
#include <string_view>
#include <memory>
#include <atomic>
#include <cstdint>
#include <vector>

#include "media/media_packet.h"
#include "transport/webrtc_transport.h"
#include "transcoder/opus_to_aac_transcoder.h"
#include "flv_muxer.h"

extern "C" {
#include <librtmp/rtmp.h>
}

// RTMP 推流器
class RtmpPusher : public WebrtcTransport::RtpReceiverObserver {
 public:
  RtmpPusher();
  ~RtmpPusher();

  bool Open(std::string_view url);
  void Start();
  void Stop();
  const std::string& Url() const;
  bool IsPushing() const;

  // 接收解包后的媒体包
  void OnRtpMediaPacket(MediaPacket::Pointer packet);

 private:
  bool EncodeAndPushVideo(MediaPacket::Pointer packet);
  bool EncodeAndPushAudio(MediaPacket::Pointer packet);
  void Cleanup();

  std::string url_;
  std::atomic<bool> pushing_{false};
  std::atomic<bool> connection_broken_{false};  // RTMP 连接是否断开

  // 【使用 librtmp】替换 FFmpeg
  RTMP* rtmp_{nullptr};
  bool flv_header_sent_{false};  // FLV header 是否已发送

  // 【参考 cpp_media_server】DTS 处理相关变量
  int64_t video_rtp_timestamp_base_{-1};  // RTP 时间戳基准
  int64_t video_dts_base_{-1};            // 输出 DTS 基准
  int64_t video_last_rtp_timestamp_{-1};  // 上一个 RTP 时间戳
  int64_t video_last_dts_{-1};            // 上一个输出 DTS，确保严格递增

  int64_t audio_rtp_timestamp_base_{-1};  // 音频 RTP 时间戳基准
  int64_t audio_dts_base_{-1};            // 音频输出 DTS 基准
  int64_t audio_last_rtp_timestamp_{-1};  // 上一个音频 RTP 时间戳
  int64_t audio_last_dts_{-1};            // 上一个音频输出 DTS

  bool first_video_packet_{true};
  bool first_audio_packet_{true};
  
  // Opus 转 AAC 转码器
  std::unique_ptr<OpusToAacTranscoder> opus_to_aac_transcoder_;

  // H.264 SPS/PPS 数据（用于生成 extradata/sequence header）
  std::vector<uint8_t> sps_data_;
  std::vector<uint8_t> pps_data_;
  bool has_sps_{false};
  bool has_pps_{false};
  bool sps_pps_sent_{false};  // SPS/PPS 序列头是否已发送
  
  // 【关键修复】缓存同一时间戳的多个 NAL unit，合并成一个 access unit
  // 问题：同一个 access unit 的多个 NAL unit（如 IDR + SEI）在不同的 MediaPacket 中到达
  // 但它们使用相同的时间戳，需要合并成一个 FLV tag 推送
  struct AccessUnitCache {
    std::vector<uint8_t> avcc_data;  // AVCC 格式的合并数据（未添加 FLV 视频头）
    int64_t timestamp_ms{-1};        // 输出时间戳（毫秒）
    int64_t rtp_timestamp_ms{-1};    // 原始 RTP 时间戳（毫秒）
    bool is_key{false};              // 是否为关键帧
    size_t nalu_count{0};            // NAL unit 数量
    int64_t first_packet_time_ms{0}; // 第一个包到达的时间（用于调试）
  };
  std::unique_ptr<AccessUnitCache> cached_access_unit_;  // 当前缓存的 access unit
  
  // 提取 SPS/PPS
  bool ExtractSpsPps(MediaPacket::Pointer packet);
  // 生成 H.264 extradata（AVCC 格式，用于序列头）
  std::vector<uint8_t> GenerateH264Extradata();
  // 发送 SPS/PPS 序列头
  bool SendSpsPpsSequenceHeader();
  // 推送缓存的 access unit
  bool PushCachedAccessUnit();
  // Annex-B → AVCC 转换
  std::vector<uint8_t> ConvertAnnexBToAvcc(const uint8_t* data, size_t size);
};

