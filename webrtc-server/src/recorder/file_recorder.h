#pragma once

#include <string>
#include <string_view>
#include <memory>
#include <atomic>
#include <cstdint>

#include "media/media_packet.h"
#include "transport/webrtc_transport.h"
#include "transcoder/opus_to_aac_transcoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/mem.h>
}

// 本地文件录制器
class FileRecorder : public WebrtcTransport::RtpReceiverObserver {
 public:
  FileRecorder();
  ~FileRecorder();

  bool Open(std::string_view file_path);
  void Start();
  void Stop();
  const std::string& FilePath() const;
  bool IsRecording() const;

  // 接收解包后的媒体包
  void OnRtpMediaPacket(MediaPacket::Pointer packet);

 private:
  bool InitVideoCodec();
  bool InitAudioCodec();
  bool EncodeAndWriteVideo(MediaPacket::Pointer packet);
  bool EncodeAndWriteAudio(MediaPacket::Pointer packet);
  void Cleanup();

  std::string file_path_;
  std::atomic<bool> recording_{false};

  // 【修复】录制使用原始文件写入（Annex-B 格式），不转封装
  FILE* raw_file_{nullptr};  // 原始 H.264 流文件句柄

  AVFormatContext* format_context_{nullptr};
  AVCodecContext* audio_codec_context_{nullptr};
  const AVCodec* audio_codec_{nullptr};
  int video_stream_index_{-1};
  int audio_stream_index_{-1};

  int64_t video_base_timestamp_{0};
  int64_t audio_base_timestamp_{0};
  bool first_video_packet_{true};
  bool first_audio_packet_{true};
  bool header_written_{false};  // FLV header 是否已写入

  AVFrame* video_frame_{nullptr};
  AVFrame* audio_frame_{nullptr};
  AVPacket* av_packet_{nullptr};
  
  // Opus 转 AAC 转码器
  std::unique_ptr<OpusToAacTranscoder> opus_to_aac_transcoder_;

  // H.264 SPS/PPS 数据（用于 extradata）
  std::vector<uint8_t> sps_data_;
  std::vector<uint8_t> pps_data_;
  bool has_sps_{false};
  bool has_pps_{false};
  bool sps_pps_written_{false};  // SPS/PPS 是否已写入文件
  
  // 缓存同一时间戳的多个 NAL unit，合并成一个 access unit
  struct AccessUnitCache {
    std::vector<uint8_t> avcc_data;  // AVCC 格式的合并数据
    int64_t timestamp_ms;            // 时间戳（毫秒）
    bool is_key;                     // 是否为关键帧
    size_t nalu_count;               // NAL unit 数量
    int64_t first_packet_time_ms;    // 第一个包到达的时间（用于超时检测）
  };
  std::unique_ptr<AccessUnitCache> cached_access_unit_;  // 当前缓存的 access unit
  
  // 提取并设置 extradata
  bool ExtractAndSetExtradata(MediaPacket::Pointer packet);
  bool SetH264Extradata();
  // 写入 FLV header（延迟到 extradata 设置后）
  bool WriteHeaderIfReady();
  // 写入缓存的 access unit
  bool WriteCachedAccessUnit();
};

