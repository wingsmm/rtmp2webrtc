#include "opus_to_aac_transcoder.h"

#include <cstring>
#include "spdlog/spdlog.h"
#include "media/media_packet_pool.h"

OpusToAacTranscoder::OpusToAacTranscoder() {}

OpusToAacTranscoder::~OpusToAacTranscoder() {
  Cleanup();
}

bool OpusToAacTranscoder::Initialize(int opus_sample_rate, int opus_channels,
                                     int aac_sample_rate, int aac_channels, int aac_bitrate) {
  opus_sample_rate_ = opus_sample_rate;
  opus_channels_ = opus_channels;
  aac_sample_rate_ = aac_sample_rate;
  aac_channels_ = aac_channels;
  aac_bitrate_ = aac_bitrate;

  if (!InitOpusDecoder()) {
    return false;
  }
  if (!InitAacEncoder()) {
    return false;
  }
  if (!InitResampler()) {
    return false;
  }

  initialized_ = true;
  return true;
}

MediaPacket::Pointer OpusToAacTranscoder::Transcode(MediaPacket::Pointer opus_packet) {
  if (!initialized_ || !opus_packet) {
    return nullptr;
  }

  spdlog::debug("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Starting, Opus size: {}, timestamp: {}", 
                opus_packet->Size(), opus_packet->TimestampMillis());

  // 1. 解码 Opus
  av_packet_unref(opus_packet_);
  
  // 创建 AVPacket 并复制数据
  int ret = av_new_packet(opus_packet_, opus_packet->Size());
  if (ret < 0) {
    spdlog::warn("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Failed to allocate packet buffer");
    return nullptr;
  }
  
  memcpy(opus_packet_->data, opus_packet->Data(), opus_packet->Size());
  opus_packet_->size = opus_packet->Size();
  opus_packet_->pts = opus_packet->TimestampMillis();
  opus_packet_->dts = opus_packet_->pts;

  spdlog::debug("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Sending packet to Opus decoder");
  ret = avcodec_send_packet(opus_decoder_context_, opus_packet_);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::warn("OpusToAacTranscoder: Failed to send packet to decoder: {}", errbuf);
    av_packet_unref(opus_packet_);
    return nullptr;
  }

  ret = avcodec_receive_frame(opus_decoder_context_, opus_frame_);
  if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
    spdlog::debug("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Decoder needs more data or EOF");
    av_packet_unref(opus_packet_);
    return nullptr;  // 需要更多数据或已结束
  } else if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::warn("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Failed to receive frame from decoder: {}", errbuf);
    av_packet_unref(opus_packet_);
    return nullptr;
  }

  spdlog::debug("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Opus decoded, samples: {}, sample_rate: {}", 
                opus_frame_->nb_samples, opus_decoder_context_->sample_rate);

  // 2. 重采样
  int64_t delay = swr_get_delay(swr_context_, opus_decoder_context_->sample_rate);
  int out_samples = av_rescale_rnd(
      delay + opus_frame_->nb_samples,
      aac_encoder_context_->sample_rate,
      opus_decoder_context_->sample_rate,
      AV_ROUND_UP);
  spdlog::debug("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Resampling, in_samples: {}, out_samples: {}", 
                opus_frame_->nb_samples, out_samples);

  if (out_samples > aac_frame_->nb_samples) {
    spdlog::warn("OpusToAacTranscoder: Output samples ({}) exceed frame size ({})",
                 out_samples, aac_frame_->nb_samples);
    out_samples = aac_frame_->nb_samples;
  }

  ret = swr_convert(swr_context_,
                    aac_frame_->data,
                    out_samples,
                    (const uint8_t**)opus_frame_->data,
                    opus_frame_->nb_samples);

  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::warn("OpusToAacTranscoder: Resampling failed: {}", errbuf);
    av_frame_unref(opus_frame_);
    av_packet_unref(opus_packet_);
    return nullptr;
  }

  if (ret == 0) {
    av_frame_unref(opus_frame_);
    av_packet_unref(opus_packet_);
    return nullptr;  // 没有输出
  }

  // 3. 编码 AAC
  aac_frame_->nb_samples = ret;
  aac_frame_->pts = av_rescale_q(opus_packet_->pts, {1, 1000}, aac_encoder_context_->time_base);

  spdlog::debug("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Sending frame to AAC encoder");
  ret = avcodec_send_frame(aac_encoder_context_, aac_frame_);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::warn("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Failed to send frame to encoder: {}", errbuf);
    av_frame_unref(opus_frame_);
    av_packet_unref(opus_packet_);
    return nullptr;
  }

  av_packet_unref(aac_packet_);
  ret = avcodec_receive_packet(aac_encoder_context_, aac_packet_);
  if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
    spdlog::debug("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Encoder needs more data or EOF");
    av_frame_unref(opus_frame_);
    av_packet_unref(opus_packet_);
    return nullptr;  // 需要更多数据或已结束
  } else if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::warn("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Failed to receive packet from encoder: {}", errbuf);
    av_frame_unref(opus_frame_);
    av_packet_unref(opus_packet_);
    return nullptr;
  }

  // 4. 创建 MediaPacket
  aac_packet_->pts = av_rescale_q(aac_packet_->pts, aac_encoder_context_->time_base, {1, 1000});
  aac_packet_->dts = aac_packet_->pts;

  auto media_packet = MediaPacketPool::GetInstance().Acquire(aac_packet_);
  media_packet->PacketType(MediaPacket::Type::kAudio);

  spdlog::debug("[W2R_DEBUG] OpusToAacTranscoder::Transcode: Transcode complete, AAC size: {}, timestamp: {}", 
                aac_packet_->size, aac_packet_->pts);

  av_frame_unref(opus_frame_);
  av_packet_unref(opus_packet_);
  return media_packet;
}

std::vector<MediaPacket::Pointer> OpusToAacTranscoder::Flush() {
  std::vector<MediaPacket::Pointer> packets;

  if (!initialized_) {
    return packets;
  }

  // 刷新解码器
  avcodec_send_packet(opus_decoder_context_, nullptr);
  while (true) {
    int ret = avcodec_receive_frame(opus_decoder_context_, opus_frame_);
    if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN)) {
      break;
    } else if (ret < 0) {
      break;
    }

    // 重采样
    int64_t delay = swr_get_delay(swr_context_, opus_decoder_context_->sample_rate);
    int out_samples = av_rescale_rnd(
        delay + opus_frame_->nb_samples,
        aac_encoder_context_->sample_rate,
        opus_decoder_context_->sample_rate,
        AV_ROUND_UP);

    if (out_samples > aac_frame_->nb_samples) {
      out_samples = aac_frame_->nb_samples;
    }

    ret = swr_convert(swr_context_,
                      aac_frame_->data,
                      out_samples,
                      (const uint8_t**)opus_frame_->data,
                      opus_frame_->nb_samples);

    if (ret > 0) {
      aac_frame_->nb_samples = ret;
      aac_frame_->pts = av_rescale_q(opus_frame_->pts, opus_decoder_context_->time_base,
                                      aac_encoder_context_->time_base);

      avcodec_send_frame(aac_encoder_context_, aac_frame_);
      while (true) {
        av_packet_unref(aac_packet_);
        ret = avcodec_receive_packet(aac_encoder_context_, aac_packet_);
        if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN)) {
          break;
        } else if (ret < 0) {
          break;
        }

        aac_packet_->pts = av_rescale_q(aac_packet_->pts, aac_encoder_context_->time_base, {1, 1000});
        aac_packet_->dts = aac_packet_->pts;

        auto media_packet = MediaPacketPool::GetInstance().Acquire(aac_packet_);
        media_packet->PacketType(MediaPacket::Type::kAudio);
        packets.push_back(media_packet);
      }
    }

    av_frame_unref(opus_frame_);
  }

  // 刷新编码器
  avcodec_send_frame(aac_encoder_context_, nullptr);
  while (true) {
    av_packet_unref(aac_packet_);
    int ret = avcodec_receive_packet(aac_encoder_context_, aac_packet_);
    if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN)) {
      break;
    } else if (ret < 0) {
      break;
    }

    aac_packet_->pts = av_rescale_q(aac_packet_->pts, aac_encoder_context_->time_base, {1, 1000});
    aac_packet_->dts = aac_packet_->pts;

    auto media_packet = MediaPacketPool::GetInstance().Acquire(aac_packet_);
    media_packet->PacketType(MediaPacket::Type::kAudio);
    packets.push_back(media_packet);
  }

  return packets;
}

void OpusToAacTranscoder::Reset() {
  if (!initialized_) {
    return;
  }

  // 刷新编码器和解码器
  avcodec_flush_buffers(opus_decoder_context_);
  avcodec_flush_buffers(aac_encoder_context_);
  swr_init(swr_context_);
}

bool OpusToAacTranscoder::IsInitialized() const {
  return initialized_;
}

bool OpusToAacTranscoder::InitOpusDecoder() {
  opus_codec_ = avcodec_find_decoder(AV_CODEC_ID_OPUS);
  if (!opus_codec_) {
    spdlog::error("OpusToAacTranscoder: Opus decoder not found");
    return false;
  }

  opus_decoder_context_ = avcodec_alloc_context3(opus_codec_);
  if (!opus_decoder_context_) {
    spdlog::error("OpusToAacTranscoder: Failed to allocate Opus decoder context");
    return false;
  }

  opus_decoder_context_->sample_rate = opus_sample_rate_;
  opus_decoder_context_->channels = opus_channels_;
  opus_decoder_context_->channel_layout = av_get_default_channel_layout(opus_channels_);

  int ret = avcodec_open2(opus_decoder_context_, opus_codec_, nullptr);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::error("OpusToAacTranscoder: Failed to open Opus decoder: {}", errbuf);
    return false;
  }

  opus_frame_ = av_frame_alloc();
  opus_packet_ = av_packet_alloc();
  if (!opus_frame_ || !opus_packet_) {
    spdlog::error("OpusToAacTranscoder: Failed to allocate Opus frame/packet");
    return false;
  }

  spdlog::info("OpusToAacTranscoder: Opus decoder initialized ({}, {}ch)", 
               opus_sample_rate_, opus_channels_);
  return true;
}

bool OpusToAacTranscoder::InitAacEncoder() {
  aac_codec_ = avcodec_find_encoder(AV_CODEC_ID_AAC);
  if (!aac_codec_) {
    spdlog::error("OpusToAacTranscoder: AAC encoder not found");
    return false;
  }

  aac_encoder_context_ = avcodec_alloc_context3(aac_codec_);
  if (!aac_encoder_context_) {
    spdlog::error("OpusToAacTranscoder: Failed to allocate AAC encoder context");
    return false;
  }

  aac_encoder_context_->codec_id = AV_CODEC_ID_AAC;
  aac_encoder_context_->codec_type = AVMEDIA_TYPE_AUDIO;
  aac_encoder_context_->sample_fmt = AV_SAMPLE_FMT_FLTP;
  aac_encoder_context_->sample_rate = aac_sample_rate_;
  aac_encoder_context_->channels = aac_channels_;
  aac_encoder_context_->channel_layout = av_get_default_channel_layout(aac_channels_);
  aac_encoder_context_->bit_rate = aac_bitrate_;
  aac_encoder_context_->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;

  int ret = avcodec_open2(aac_encoder_context_, aac_codec_, nullptr);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::error("OpusToAacTranscoder: Failed to open AAC encoder: {}", errbuf);
    return false;
  }

  aac_frame_ = av_frame_alloc();
  aac_packet_ = av_packet_alloc();
  if (!aac_frame_ || !aac_packet_) {
    spdlog::error("OpusToAacTranscoder: Failed to allocate AAC frame/packet");
    return false;
  }

  aac_frame_->format = aac_encoder_context_->sample_fmt;
  aac_frame_->channel_layout = aac_encoder_context_->channel_layout;
  aac_frame_->channels = aac_encoder_context_->channels;
  aac_frame_->sample_rate = aac_encoder_context_->sample_rate;
  aac_frame_->nb_samples = aac_encoder_context_->frame_size;

  ret = av_frame_get_buffer(aac_frame_, 0);
  if (ret < 0) {
    spdlog::error("OpusToAacTranscoder: Failed to allocate AAC frame buffer");
    return false;
  }

  spdlog::info("OpusToAacTranscoder: AAC encoder initialized ({}, {}ch, {}bps)", 
               aac_sample_rate_, aac_channels_, aac_bitrate_);
  return true;
}

bool OpusToAacTranscoder::InitResampler() {
  swr_context_ = swr_alloc_set_opts(
      nullptr,
      av_get_default_channel_layout(aac_channels_),  // 输出通道布局
      AV_SAMPLE_FMT_FLTP,                            // 输出采样格式
      aac_sample_rate_,                              // 输出采样率
      av_get_default_channel_layout(opus_channels_), // 输入通道布局
      AV_SAMPLE_FMT_FLTP,                            // 输入采样格式（Opus 解码后）
      opus_sample_rate_,                             // 输入采样率
      0,                                             // 日志偏移
      nullptr);

  if (!swr_context_) {
    spdlog::error("OpusToAacTranscoder: Failed to allocate resampler context");
    return false;
  }

  int ret = swr_init(swr_context_);
  if (ret < 0) {
    spdlog::error("OpusToAacTranscoder: Failed to initialize resampler");
    return false;
  }

  spdlog::info("OpusToAacTranscoder: Resampler initialized ({}->{}Hz, {}->{}ch)",
               opus_sample_rate_, aac_sample_rate_, opus_channels_, aac_channels_);
  return true;
}

void OpusToAacTranscoder::Cleanup() {
  if (opus_decoder_context_) {
    avcodec_free_context(&opus_decoder_context_);
    opus_decoder_context_ = nullptr;
  }

  if (aac_encoder_context_) {
    avcodec_free_context(&aac_encoder_context_);
    aac_encoder_context_ = nullptr;
  }

  if (opus_frame_) {
    av_frame_free(&opus_frame_);
  }

  if (aac_frame_) {
    av_frame_free(&aac_frame_);
  }

  if (opus_packet_) {
    av_packet_free(&opus_packet_);
  }

  if (aac_packet_) {
    av_packet_free(&aac_packet_);
  }

  if (swr_context_) {
    swr_free(&swr_context_);
  }

  initialized_ = false;
}

