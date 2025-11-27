#pragma once

#include <memory>
#include <cstdint>

#include "media/media_packet.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libswresample/swresample.h>
}

// Opus 转 AAC 转码器
class OpusToAacTranscoder {
 public:
  OpusToAacTranscoder();
  ~OpusToAacTranscoder();

  bool Initialize(int opus_sample_rate, int opus_channels,
                  int aac_sample_rate, int aac_channels, int aac_bitrate);

  MediaPacket::Pointer Transcode(MediaPacket::Pointer opus_packet);

  std::vector<MediaPacket::Pointer> Flush();

  void Reset();

  bool IsInitialized() const;

 private:
  bool InitOpusDecoder();
  bool InitAacEncoder();
  bool InitResampler();
  void Cleanup();

  // Opus 解码器
  AVCodecContext* opus_decoder_context_{nullptr};
  const AVCodec* opus_codec_{nullptr};
  AVFrame* opus_frame_{nullptr};
  AVPacket* opus_packet_{nullptr};

  // AAC 编码器
  AVCodecContext* aac_encoder_context_{nullptr};
  const AVCodec* aac_codec_{nullptr};
  AVFrame* aac_frame_{nullptr};
  AVPacket* aac_packet_{nullptr};

  // 重采样器
  SwrContext* swr_context_{nullptr};

  // 参数
  int opus_sample_rate_{48000};
  int opus_channels_{2};
  int aac_sample_rate_{44100};
  int aac_channels_{2};
  int aac_bitrate_{128000};

  // 状态
  bool initialized_{false};
};

