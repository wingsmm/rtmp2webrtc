#include "flv_muxer.h"
#include "spdlog/spdlog.h"

// 写入 2 字节（big-endian）
static void Write2Bytes(uint8_t* p, uint16_t value) {
  p[0] = (value >> 8) & 0xFF;
  p[1] = value & 0xFF;
}

// 写入 3 字节（big-endian）
static void Write3Bytes(uint8_t* p, uint32_t value) {
  p[0] = (value >> 16) & 0xFF;
  p[1] = (value >> 8) & 0xFF;
  p[2] = value & 0xFF;
}

// 写入 4 字节（big-endian）
static void Write4Bytes(uint8_t* p, uint32_t value) {
  p[0] = (value >> 24) & 0xFF;
  p[1] = (value >> 16) & 0xFF;
  p[2] = (value >> 8) & 0xFF;
  p[3] = value & 0xFF;
}

// 读取 3 字节（big-endian）
static uint32_t Read3Bytes(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 16) |
         (static_cast<uint32_t>(p[1]) << 8) |
         static_cast<uint32_t>(p[2]);
}

bool FlvMuxer::AddFlvVideoHeader(std::vector<uint8_t>& buffer,
                                  bool is_key_frame,
                                  bool is_seq_header,
                                  int64_t pts,
                                  int64_t dts) {
  // 在数据前预留 5 字节空间
  buffer.insert(buffer.begin(), 5, 0);
  uint8_t* p = buffer.data();

  // p[0]: codec type + frame type
  p[0] = FLV_VIDEO_H264_CODEC;
  if (is_key_frame || is_seq_header) {
    p[0] |= FLV_VIDEO_KEY_FLAG;
  } else {
    p[0] |= FLV_VIDEO_INTER_FLAG;
  }

  // p[1]: AVC packet type (0x00 = seq header, 0x01 = NALU)
  p[1] = is_seq_header ? FLV_VIDEO_AVC_SEQHDR : FLV_VIDEO_AVC_NALU;

  // p[2-4]: PTS - DTS (3 字节，big-endian)
  // H.264 没有 B 帧，所以 PTS = DTS，ts_delta = 0
  uint32_t ts_delta = (pts > dts) ? static_cast<uint32_t>(pts - dts) : 0;
  Write3Bytes(p + 2, ts_delta);

  return true;
}

bool FlvMuxer::AddFlvAudioHeader(std::vector<uint8_t>& buffer,
                                  bool is_seq_header) {
  // 在数据前预留 2 字节空间
  buffer.insert(buffer.begin(), 2, 0);
  uint8_t* p = buffer.data();

  // p[0]: codec type (AAC) + sample rate (44100) + sample size (16bit) + channel (stereo)
  // FLV_AUDIO_AAC_CODEC (0xa0) | FLV_SAMPLERATE_44100HZ (0x0c) | FLV_SAMPLESSIZE_16BIT (0x02) | FLV_STEREO (0x01)
  p[0] = FLV_AUDIO_AAC_CODEC | 0x0c | 0x02 | 0x01;

  // p[1]: AAC packet type (0x00 = seq header, 0x01 = raw AAC)
  p[1] = is_seq_header ? 0x00 : 0x01;

  return true;
}

std::vector<uint8_t> FlvMuxer::CreateFlvVideoTag(const std::vector<uint8_t>& data,
                                                  uint32_t timestamp,
                                                  bool is_key_frame,
                                                  bool is_seq_header) {
  size_t data_size = data.size();
  size_t media_size = data_size;
  size_t tag_size = 11 + media_size + 4;
  
  std::vector<uint8_t> tag(tag_size);
  uint8_t* p = tag.data();
  
  // FLV Tag Header (11 bytes)
  p[0] = FLV_TAG_VIDEO;  // Tag Type
  
  // Data Size (24 bits, big-endian)
  Write3Bytes(p + 1, static_cast<uint32_t>(media_size));
  
  // Timestamp (24 bits) + Timestamp Extended (8 bits)
  uint32_t timestamp_base = timestamp & 0xFFFFFF;
  uint8_t timestamp_ext = (timestamp >> 24) & 0xFF;
  Write3Bytes(p + 4, timestamp_base);
  p[7] = timestamp_ext;
  
  // Stream ID (24 bits, always 0)
  p[8] = 0;
  p[9] = 0;
  p[10] = 0;
  
  memcpy(p + 11, data.data(), data_size);
  
  uint32_t prev_size = 11 + media_size;
  Write4Bytes(p + 11 + media_size, prev_size);
  
  return tag;
}

std::vector<uint8_t> FlvMuxer::CreateFlvAudioTag(const std::vector<uint8_t>& data,
                                                  uint32_t timestamp,
                                                  bool is_seq_header) {
  size_t data_size = data.size();
  size_t media_size = data_size;
  size_t tag_size = 11 + media_size + 4;
  
  std::vector<uint8_t> tag(tag_size);
  uint8_t* p = tag.data();
  
  // FLV Tag Header (11 bytes)
  p[0] = FLV_TAG_AUDIO;  // Tag Type
  
  // Data Size (24 bits, big-endian)
  Write3Bytes(p + 1, static_cast<uint32_t>(media_size));
  
  // Timestamp (24 bits) + Timestamp Extended (8 bits)
  uint32_t timestamp_base = timestamp & 0xFFFFFF;
  uint8_t timestamp_ext = (timestamp >> 24) & 0xFF;
  Write3Bytes(p + 4, timestamp_base);
  p[7] = timestamp_ext;
  
  // Stream ID (24 bits, always 0)
  p[8] = 0;
  p[9] = 0;
  p[10] = 0;
  
  // Audio Media Header (2 bytes)
  // 如果数据已经包含 FLV 音频头，直接复制；否则需要添加
  if (data_size >= 2 && (data[0] & 0xF0) == FLV_AUDIO_AAC_CODEC) {
    // 数据已经包含 FLV 音频头
    memcpy(p + 11, data.data(), data_size);
  } else {
    // 需要添加 FLV 音频头
    // FLV_AUDIO_AAC_CODEC (0xa0) | FLV_SAMPLERATE_44100HZ (0x0c) | FLV_SAMPLESSIZE_16BIT (0x02) | FLV_STEREO (0x01)
    p[11] = FLV_AUDIO_AAC_CODEC | 0x0c | 0x02 | 0x01;
    p[12] = is_seq_header ? 0x00 : 0x01;  // AAC packet type
    if (data_size > 0) {
      memcpy(p + 13, data.data(), data_size);
    }
  }
  
  uint32_t prev_size = 11 + media_size;
  Write4Bytes(p + 11 + media_size, prev_size);
  
  return tag;
}

std::vector<uint8_t> FlvMuxer::GenerateFlvHeader(bool has_video, bool has_audio) {
  std::vector<uint8_t> header(13, 0);

  // FLV signature: "FLV"
  header[0] = 'F';
  header[1] = 'L';
  header[2] = 'V';
  header[3] = 0x01;  // version

  // Type flags
  uint8_t flags = 0;
  if (has_video) {
    flags |= 0x01;
  }
  if (has_audio) {
    flags |= 0x04;
  }
  header[4] = flags;

  // Data offset (9 bytes for header, 4 bytes for previous tag size = 13)
  Write4Bytes(header.data() + 5, 9);

  // Previous tag size (0 for header)
  Write4Bytes(header.data() + 9, 0);

  return header;
}

