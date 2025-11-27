#pragma once

#include <cstdint>
#include <vector>
#include <memory>
#include "media/media_packet.h"

// FLV 格式常量（参考 cpp_media_server/src/format/flv/flv_pub.hpp）
#define FLV_TAG_AUDIO 0x08
#define FLV_TAG_VIDEO 0x09

#define FLV_VIDEO_KEY_FLAG   0x10
#define FLV_VIDEO_INTER_FLAG 0x20

#define FLV_VIDEO_AVC_SEQHDR 0x00
#define FLV_VIDEO_AVC_NALU   0x01

#define FLV_VIDEO_H264_CODEC 0x07

#define FLV_AUDIO_AAC_CODEC  0xa0

// FLV muxer：生成完整的 FLV tag（用于 librtmp）
// 参考：cpp_media_server/src/format/flv/flv_mux.cpp
class FlvMuxer {
 public:
  // 生成完整的 FLV 视频 tag
  // 格式：11 字节 tag header + 5 字节视频媒体头 + AVCC 数据 + 4 字节 previous tag size
  // data: AVCC 格式的 H.264 数据（已包含 FLV 视频媒体头，通过 AddFlvVideoHeader 添加）
  // timestamp: 时间戳（毫秒）
  // is_key_frame: 是否为关键帧
  // is_seq_header: 是否为序列头（SPS/PPS）
  static std::vector<uint8_t> CreateFlvVideoTag(const std::vector<uint8_t>& data,
                                                 uint32_t timestamp,
                                                 bool is_key_frame,
                                                 bool is_seq_header);

  // 生成完整的 FLV 音频 tag
  // 格式：11 字节 tag header + 2 字节音频媒体头 + AAC 数据 + 4 字节 previous tag size
  // data: AAC 原始数据
  // timestamp: 时间戳（毫秒）
  // is_seq_header: 是否为序列头（AAC config）
  static std::vector<uint8_t> CreateFlvAudioTag(const std::vector<uint8_t>& data,
                                                 uint32_t timestamp,
                                                 bool is_seq_header);

  // 添加 FLV 视频媒体头（5 字节）到 AVCC 数据前
  // 在 AVCC 格式数据前添加 FLV 视频标签头
  // p[0]: codec type + frame type
  // p[1]: AVC packet type (0x00 = seq header, 0x01 = NALU)
  // p[2-4]: PTS - DTS (3 字节)
  static bool AddFlvVideoHeader(std::vector<uint8_t>& buffer,
                                 bool is_key_frame,
                                 bool is_seq_header,
                                 int64_t pts,
                                 int64_t dts);

  // 添加 FLV 音频媒体头（2 字节）到 AAC 数据前
  // p[0]: codec type + sample rate + sample size + channel
  // p[1]: AAC packet type (0x00 = seq header, 0x01 = raw AAC)
  static bool AddFlvAudioHeader(std::vector<uint8_t>& buffer,
                                 bool is_seq_header);

  // 生成 FLV 文件头（13 字节）
  // 格式：FLV + version + flags + data_offset
  static std::vector<uint8_t> GenerateFlvHeader(bool has_video, bool has_audio);
};

