#include "file_recorder.h"

#include <cstring>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <ctime>
#include "spdlog/spdlog.h"
#include "utils.h"

FileRecorder::FileRecorder() {}

FileRecorder::~FileRecorder() {
  Cleanup();
}

bool FileRecorder::Open(std::string_view file_path) {
  std::string path_str(file_path);
  
  // 检查路径是目录还是文件
  std::filesystem::path path(path_str);
  std::string final_path;
  
  if (std::filesystem::is_directory(path) || (!std::filesystem::exists(path) && path_str.back() != '/' && path_str.find('.') == std::string::npos)) {
    // 是目录或不存在且没有扩展名，生成文件名
    auto now = std::time(nullptr);
    auto tm = *std::localtime(&now);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y%m%d_%H%M%S");
    std::string timestamp = oss.str();
    
    // 确保目录存在
    if (!std::filesystem::exists(path)) {
      std::filesystem::create_directories(path);
    }
    
    final_path = (path / ("record_" + timestamp + ".h264")).string();
    spdlog::info("FileRecorder: Path is directory or doesn't exist, generating filename: {}", final_path);
  } else {
    // 是文件，直接使用
    final_path = path_str;
    // 确保父目录存在
    std::filesystem::path parent = std::filesystem::path(final_path).parent_path();
    if (!parent.empty() && !std::filesystem::exists(parent)) {
      std::filesystem::create_directories(parent);
    }
    spdlog::info("FileRecorder: Using provided file path: {}", final_path);
  }
  
  file_path_ = final_path;
  
  // 【修复】录制使用原始文件写入（Annex-B 格式），不转封装
  // 目的：保存原始数据用于调试推流问题
  // 直接打开文件，不使用 FFmpeg 格式封装
  raw_file_ = fopen(file_path_.c_str(), "wb");
  if (!raw_file_) {
    spdlog::error("FileRecorder: Failed to open file for writing: {}", file_path_);
    return false;
  }
  
  spdlog::info("FileRecorder: Opened file path: {} (raw H.264 Annex-B format)", file_path_);
  return true;
}

void FileRecorder::Start() {
  if (recording_.exchange(true)) {
    spdlog::warn("FileRecorder: Already recording to {}", file_path_);
    return;
  }

  if (!raw_file_) {
    spdlog::error("FileRecorder::Start: File not opened, call Open() first");
    recording_ = false;
    return;
  }

  spdlog::info("FileRecorder::Start: Started recording to {} (raw Annex-B format)", file_path_);
  
  // 【修复】录制使用原始 Annex-B 格式，不需要初始化 codec、extradata 等
  // 直接写入原始数据即可
  header_written_ = true;  // 原始格式不需要 header
}

void FileRecorder::Stop() {
  if (!recording_.exchange(false)) {
    return;
  }

  // 写入剩余的缓存 access unit（Annex-B 格式）
  if (cached_access_unit_) {
    if (!WriteCachedAccessUnit()) {
      spdlog::warn("FileRecorder::Stop: Failed to write cached access unit");
    }
    cached_access_unit_.reset();
  }

  // 关闭原始文件
  if (raw_file_) {
    fflush(raw_file_);
    fclose(raw_file_);
    raw_file_ = nullptr;
  }

  spdlog::info("FileRecorder: Stopped recording to {}", file_path_);
}

const std::string& FileRecorder::FilePath() const {
  return file_path_;
}

bool FileRecorder::IsRecording() const {
  return recording_.load();
}

void FileRecorder::OnRtpMediaPacket(MediaPacket::Pointer packet) {
  if (!recording_.load() || !packet) {
    return;
  }

  if (packet->PacketType() == MediaPacket::Type::kVideo) {
    EncodeAndWriteVideo(packet);
  } else if (packet->PacketType() == MediaPacket::Type::kAudio) {
    EncodeAndWriteAudio(packet);
  }
}

bool FileRecorder::InitVideoCodec() {
  AVStream* video_stream = avformat_new_stream(format_context_, nullptr);
  if (!video_stream) {
    spdlog::error("FileRecorder: Failed to create video stream");
    return false;
  }

  video_stream_index_ = video_stream->index;
  
  video_stream->codecpar->codec_id = AV_CODEC_ID_H264;
  video_stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
  video_stream->codecpar->codec_tag = 0;
  video_stream->codecpar->width = 1280;
  video_stream->codecpar->height = 720;
  video_stream->codecpar->format = AV_PIX_FMT_YUV420P;
  
  video_stream->time_base = {1, 1000};
  video_stream->avg_frame_rate = {30, 1};
  
  spdlog::info("FileRecorder: Video codec initialized (H.264, 30fps)");
  return true;
}

bool FileRecorder::InitAudioCodec() {
  audio_codec_ = avcodec_find_encoder(AV_CODEC_ID_AAC);
  if (!audio_codec_) {
    spdlog::error("FileRecorder: AAC codec not found");
    return false;
  }

  audio_codec_context_ = avcodec_alloc_context3(audio_codec_);
  if (!audio_codec_context_) {
    spdlog::error("FileRecorder: Failed to allocate audio codec context");
    return false;
  }

  audio_codec_context_->codec_id = AV_CODEC_ID_AAC;
  audio_codec_context_->codec_type = AVMEDIA_TYPE_AUDIO;
  audio_codec_context_->sample_fmt = AV_SAMPLE_FMT_FLTP;
  audio_codec_context_->sample_rate = 44100;
  audio_codec_context_->channels = 2;
  audio_codec_context_->channel_layout = av_get_default_channel_layout(2);
  audio_codec_context_->bit_rate = 128000;
  audio_codec_context_->time_base = {1, 1000};

  int ret = avcodec_open2(audio_codec_context_, audio_codec_, nullptr);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::error("FileRecorder: Failed to open audio codec: {}", errbuf);
    return false;
  }

  AVStream* audio_stream = avformat_new_stream(format_context_, audio_codec_);
  if (!audio_stream) {
    spdlog::error("FileRecorder: Failed to create audio stream");
    return false;
  }

  audio_stream_index_ = audio_stream->index;

  if (avcodec_parameters_from_context(audio_stream->codecpar, audio_codec_context_) < 0) {
    spdlog::error("FileRecorder: Failed to copy audio codec parameters");
    return false;
  }

  audio_stream->time_base = audio_codec_context_->time_base;

  spdlog::info("FileRecorder: Audio codec initialized (AAC, 44.1kHz, 2ch, 128kbps)");
  return true;
}

bool FileRecorder::EncodeAndWriteVideo(MediaPacket::Pointer packet) {
  if (!packet || !raw_file_) {
    spdlog::warn("[W2R_DEBUG] FileRecorder::EncodeAndWriteVideo: Invalid state");
    return false;
  }

  // 检查是否在录制
  if (!recording_.load()) {
    return false;
  }
  
  // 【修复】录制直接写入原始 Annex-B 格式数据，不转封装
  // 目的：保存原始数据用于调试推流问题
  const uint8_t* src_data = packet->Data();
  size_t src_size = packet->Size();
  
  // 【新增】提取 SPS/PPS 参数集（如果还没有提取到）
  if (!has_sps_ || !has_pps_) {
    ExtractAndSetExtradata(packet);
  }
  
  // 【新增】如果还没有写入 SPS/PPS，在第一个关键帧前写入
  if (!sps_pps_written_ && has_sps_ && has_pps_) {
    // 写入 SPS
    std::vector<uint8_t> sps_with_startcode = {0x00, 0x00, 0x00, 0x01};
    sps_with_startcode.insert(sps_with_startcode.end(), sps_data_.begin(), sps_data_.end());
    size_t written = fwrite(sps_with_startcode.data(), 1, sps_with_startcode.size(), raw_file_);
    if (written != sps_with_startcode.size()) {
      spdlog::error("[W2R_DEBUG] FileRecorder::EncodeAndWriteVideo: Failed to write SPS to file");
      recording_.store(false);
      return false;
    }
    
    // 写入 PPS
    std::vector<uint8_t> pps_with_startcode = {0x00, 0x00, 0x00, 0x01};
    pps_with_startcode.insert(pps_with_startcode.end(), pps_data_.begin(), pps_data_.end());
    written = fwrite(pps_with_startcode.data(), 1, pps_with_startcode.size(), raw_file_);
    if (written != pps_with_startcode.size()) {
      spdlog::error("[W2R_DEBUG] FileRecorder::EncodeAndWriteVideo: Failed to write PPS to file");
      recording_.store(false);
      return false;
    }
    
    sps_pps_written_ = true;
    spdlog::info("[W2R_DEBUG] FileRecorder::EncodeAndWriteVideo: SPS/PPS written to file (SPS: {}, PPS: {})", 
                 sps_data_.size(), pps_data_.size());
  }
  
  // 直接写入原始 Annex-B 数据到文件
  size_t written = fwrite(src_data, 1, src_size, raw_file_);
  if (written != src_size) {
    spdlog::error("[W2R_DEBUG] FileRecorder::EncodeAndWriteVideo: Failed to write data to file (written: {}, expected: {})", 
                  written, src_size);
    recording_.store(false);
    return false;
  }
  
  // 刷新缓冲区，确保数据写入磁盘
  fflush(raw_file_);
  
  static uint32_t write_count = 0;
  write_count++;
  bool is_key = packet->IsKey();
  bool should_log = is_key || (write_count % 100 == 0) || (write_count == 1);
  
  if (should_log) {
    spdlog::info("[W2R_DEBUG] FileRecorder::EncodeAndWriteVideo: Written raw Annex-B data #{} - size: {}, timestamp: {}, is_key: {}", 
                 write_count, src_size, packet->TimestampMillis(), is_key);
  }
  
  return true;
}

bool FileRecorder::EncodeAndWriteAudio(MediaPacket::Pointer packet) {
  // 【修复】录制只保存视频（H.264），不保存音频
  // 目的：简化录制，专注于调试视频推流问题
  // 音频可以后续添加，目前先忽略
  return true;

  spdlog::debug("[W2R_DEBUG] FileRecorder::EncodeAndWriteAudio: Transcoding Opus to AAC, size: {}, timestamp: {}", 
                packet->Size(), packet->TimestampMillis());

  // Opus 转 AAC
  auto aac_packet = opus_to_aac_transcoder_->Transcode(packet);
  if (!aac_packet) {
    spdlog::debug("[W2R_DEBUG] FileRecorder::EncodeAndWriteAudio: Transcode returned null (buffering)");
    // 转码可能返回空（缓冲中），这是正常的
    return true;
  }

  spdlog::debug("[W2R_DEBUG] FileRecorder::EncodeAndWriteAudio: Transcode successful, AAC size: {}, timestamp: {}", 
                aac_packet->Size(), aac_packet->TimestampMillis());

  // 创建 AVPacket
  AVPacket* pkt = av_packet_alloc();
  if (!pkt) {
    spdlog::error("FileRecorder: Failed to allocate AVPacket for audio");
    return false;
  }

  // 分配并复制数据
  int ret = av_new_packet(pkt, aac_packet->Size());
  if (ret < 0) {
    av_packet_free(&pkt);
    spdlog::error("FileRecorder: Failed to allocate AVPacket buffer for audio");
    return false;
  }
  
  memcpy(pkt->data, aac_packet->Data(), aac_packet->Size());
  pkt->size = aac_packet->Size();

  // 设置时间戳
  AVStream* stream = format_context_->streams[audio_stream_index_];
  int64_t timestamp_ms = aac_packet->TimestampMillis();
  
  if (first_audio_packet_) {
    audio_base_timestamp_ = timestamp_ms;
    first_audio_packet_ = false;
  }
  
  // 转换为流的时间基
  pkt->pts = av_rescale_q(timestamp_ms - audio_base_timestamp_,
                          {1, 1000}, stream->time_base);
  pkt->dts = pkt->pts;
  
  pkt->stream_index = audio_stream_index_;

  // 推送
  ret = av_interleaved_write_frame(format_context_, pkt);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::error("[W2R_DEBUG] FileRecorder::EncodeAndWriteAudio: Failed to write audio frame: {} (error code: {})", 
                  errbuf, ret);
    
    // 文件写入错误，直接停止录制
    recording_.store(false);
    spdlog::error("FileRecorder::EncodeAndWriteAudio: Failed to write file, stopping recording");
    
    av_packet_free(&pkt);
    return false;
  }

  // 刷新缓冲区，确保数据写入磁盘
  if (format_context_->pb) {
    avio_flush(format_context_->pb);
  }

  spdlog::debug("[W2R_DEBUG] FileRecorder::EncodeAndWriteAudio: Audio frame pushed successfully, pts: {}", pkt->pts);
  av_packet_free(&pkt);
  return true;
}


bool FileRecorder::ExtractAndSetExtradata(MediaPacket::Pointer packet) {
  if (!packet || packet->Size() < 5) {
    return false;
  }

  const uint8_t* data = packet->Data();
  size_t size = packet->Size();
  size_t pos = 0;
  bool found_sps = false;
  bool found_pps = false;

  // 【关键修复】遍历所有 NAL 单元（STAP-A 聚合包可能包含多个 NAL 单元）
  // MediaPacket 格式：0x00000001 [NAL1] 0x00000001 [NAL2] ...
  // 【问题 5】注意：如果 SPS/PPS 在 payload_type 51 的包中，且该包被忽略，则无法提取
  // 需要确保所有 H.264 payload types 的包都被处理，包括可能的 payload_type 51
  // 参考：docs/webrtc2实现文档.md - 问题解决记录 - 问题 5
  while (pos + 4 < size) {
    // 检查起始码 0x00000001
    if (data[pos] != 0x00 || data[pos + 1] != 0x00 || 
        data[pos + 2] != 0x00 || data[pos + 3] != 0x01) {
      // 不是起始码，尝试查找下一个起始码
      pos++;
      continue;
    }

    // 找到起始码，提取 NAL 类型
    if (pos + 4 >= size) {
      break;
    }
    uint8_t nal_type = data[pos + 4] & 0x1F;

    // 查找下一个起始码，确定当前 NAL 单元的结束位置
    size_t nalu_start = pos + 4;  // NAL 单元数据开始位置（不包含起始码）
    size_t nalu_end = size;  // 默认到数据末尾
    
    // 查找下一个起始码
    for (size_t i = pos + 5; i + 3 < size; i++) {
      if (data[i] == 0x00 && data[i + 1] == 0x00 && 
          data[i + 2] == 0x00 && data[i + 3] == 0x01) {
        nalu_end = i;  // 找到下一个起始码，当前 NAL 单元结束
        break;
      }
    }

    size_t nalu_size = nalu_end - nalu_start;

    // SPS (nal_type = 7)
    if (nal_type == 7 && !has_sps_ && nalu_size > 0) {
      // 【修复】限制 SPS 大小，避免提取错误（正常 SPS 应该小于 256 字节）
      // 如果 nalu_size 过大，可能是没有找到下一个起始码，导致把整个包都当作 SPS
      if (nalu_size > 256) {
        spdlog::warn("[W2R_DEBUG] FileRecorder::ExtractAndSetExtradata: SPS size too large ({}), likely extraction error, skipping", nalu_size);
        // 移动到下一个位置继续查找
        pos++;
        continue;
      }
      sps_data_.assign(data + nalu_start, data + nalu_end);
      has_sps_ = true;
      found_sps = true;
      spdlog::info("[W2R_DEBUG] FileRecorder::ExtractAndSetExtradata: SPS extracted, size: {}", sps_data_.size());
    }

    // PPS (nal_type = 8)
    if (nal_type == 8 && !has_pps_ && nalu_size > 0) {
      // 【修复】限制 PPS 大小，避免提取错误（正常 PPS 应该小于 256 字节）
      if (nalu_size > 256) {
        spdlog::warn("[W2R_DEBUG] FileRecorder::ExtractAndSetExtradata: PPS size too large ({}), likely extraction error, skipping", nalu_size);
        // 移动到下一个位置继续查找
        pos++;
        continue;
      }
      pps_data_.assign(data + nalu_start, data + nalu_end);
      has_pps_ = true;
      found_pps = true;
      spdlog::info("[W2R_DEBUG] FileRecorder::ExtractAndSetExtradata: PPS extracted, size: {}", pps_data_.size());
    }

    // 如果 SPS 和 PPS 都已找到，设置 extradata
    if (has_sps_ && has_pps_) {
      return SetH264Extradata();
    }

    // 移动到下一个起始码位置
    if (nalu_end >= size) {
      break;  // 已到数据末尾
    }
    pos = nalu_end;
  }

  // 如果找到了新的 SPS 或 PPS，返回 true
  return found_sps || found_pps;
}

bool FileRecorder::SetH264Extradata() {
  if (!has_sps_ || !has_pps_ || video_stream_index_ < 0) {
    return false;
  }

  // 检查 SPS 数据是否足够（至少需要 4 字节：NAL 头 + profile + compat + level）
  if (sps_data_.size() < 4) {
    spdlog::warn("[W2R_DEBUG] FileRecorder::SetH264Extradata: SPS data too small: {}", sps_data_.size());
    return false;
  }

  AVStream* stream = format_context_->streams[video_stream_index_];
  if (!stream || !stream->codecpar) {
    return false;
  }

  // 构建 AVCC 格式的 extradata
  // 格式：{0x01, profile, profile_compat, level, 0xFF | (sps_count & 0x1F), sps_size (2 bytes), sps_data, pps_count, pps_size (2 bytes), pps_data}
  std::vector<uint8_t> extradata;
  extradata.reserve(11 + sps_data_.size() + pps_data_.size());

  // AVCC header
  extradata.push_back(0x01);  // configurationVersion
  extradata.push_back(sps_data_[1]);  // AVCProfileIndication (profile_idc)
  extradata.push_back(sps_data_[2]);  // profile_compatibility
  extradata.push_back(sps_data_[3]);  // AVCLevelIndication (level_idc)
  extradata.push_back(0xFF);  // lengthSizeMinusOne (0xFF = 4 bytes)

  // SPS
  extradata.push_back(0xE1);  // numOfSequenceParameterSets (0xE1 = 1, with reserved bits)
  extradata.push_back((sps_data_.size() >> 8) & 0xFF);  // SPS length (high byte)
  extradata.push_back(sps_data_.size() & 0xFF);  // SPS length (low byte)
  extradata.insert(extradata.end(), sps_data_.begin(), sps_data_.end());

  // PPS
  extradata.push_back(0x01);  // numOfPictureParameterSets
  extradata.push_back((pps_data_.size() >> 8) & 0xFF);  // PPS length (high byte)
  extradata.push_back(pps_data_.size() & 0xFF);  // PPS length (low byte)
  extradata.insert(extradata.end(), pps_data_.begin(), pps_data_.end());

  // 设置 extradata
  if (stream->codecpar->extradata) {
    av_free(stream->codecpar->extradata);
  }
  stream->codecpar->extradata_size = extradata.size();
  stream->codecpar->extradata = (uint8_t*)av_malloc(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE);
  if (!stream->codecpar->extradata) {
    spdlog::error("[W2R_DEBUG] FileRecorder::SetH264Extradata: Failed to allocate extradata buffer");
    return false;
  }
  memcpy(stream->codecpar->extradata, extradata.data(), extradata.size());
  memset(stream->codecpar->extradata + extradata.size(), 0, AV_INPUT_BUFFER_PADDING_SIZE);

  spdlog::info("[W2R_DEBUG] FileRecorder::SetH264Extradata: Extradata set successfully, size: {} (SPS: {}, PPS: {})", 
               extradata.size(), sps_data_.size(), pps_data_.size());

  return true;
}

void FileRecorder::Cleanup() {
  opus_to_aac_transcoder_.reset();
  
  if (audio_codec_context_) {
    avcodec_free_context(&audio_codec_context_);
    audio_codec_context_ = nullptr;
  }
  
  if (format_context_) {
    if (format_context_->pb) {
      avio_closep(&format_context_->pb);
    }
    avformat_free_context(format_context_);
    format_context_ = nullptr;
  }
  
  if (video_frame_) {
    av_frame_free(&video_frame_);
  }
  
  if (audio_frame_) {
    av_frame_free(&audio_frame_);
  }
  
  if (av_packet_) {
    av_packet_free(&av_packet_);
  }
  
  video_stream_index_ = -1;
  audio_stream_index_ = -1;
  first_video_packet_ = true;
  first_audio_packet_ = true;
  video_base_timestamp_ = 0;
  audio_base_timestamp_ = 0;
  
  sps_data_.clear();
  pps_data_.clear();
  has_sps_ = false;
  has_pps_ = false;
  sps_pps_written_ = false;
}

bool FileRecorder::WriteHeaderIfReady() {
  if (header_written_) {
    return true;  // Header 已写入
  }

  if (!format_context_ || !format_context_->pb) {
    spdlog::error("[W2R_DEBUG] FileRecorder::WriteHeaderIfReady: Format context or IO context not initialized");
    return false;
  }

  // 确保 extradata 已设置
  if (!has_sps_ || !has_pps_ || video_stream_index_ < 0) {
    spdlog::warn("[W2R_DEBUG] FileRecorder::WriteHeaderIfReady: Extradata not ready (has_sps: {}, has_pps: {})", 
                 has_sps_, has_pps_);
    return false;
  }

  AVStream* stream = format_context_->streams[video_stream_index_];
  if (!stream || !stream->codecpar || !stream->codecpar->extradata || stream->codecpar->extradata_size == 0) {
    spdlog::warn("[W2R_DEBUG] FileRecorder::WriteHeaderIfReady: Extradata not set in codecpar");
    return false;
  }

  spdlog::info("[W2R_DEBUG] FileRecorder::WriteHeaderIfReady: Writing FLV header with extradata (size: {})", 
               stream->codecpar->extradata_size);
  spdlog::info("[W2R_DEBUG] FileRecorder::WriteHeaderIfReady: Video stream time_base before write_header: {}/{}", 
               stream->time_base.num, stream->time_base.den);
  
  int ret = avformat_write_header(format_context_, nullptr);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::error("[W2R_DEBUG] FileRecorder::WriteHeaderIfReady: Failed to write header: {}", errbuf);
    return false;
  }

  // 【关键修复】检查 write_header 后 time_base 是否被修改
  // FLV 格式可能会修改 time_base，需要记录实际值
  spdlog::info("[W2R_DEBUG] FileRecorder::WriteHeaderIfReady: Video stream time_base after write_header: {}/{}", 
               stream->time_base.num, stream->time_base.den);

  header_written_ = true;
  spdlog::info("[W2R_DEBUG] FileRecorder::WriteHeaderIfReady: FLV header written successfully");
  return true;
}

bool FileRecorder::WriteCachedAccessUnit() {
  if (!cached_access_unit_ || cached_access_unit_->avcc_data.empty()) {
    return true;  // 没有缓存，返回成功
  }

  if (!format_context_ || video_stream_index_ < 0) {
    spdlog::warn("[W2R_DEBUG] FileRecorder::WriteCachedAccessUnit: Invalid state");
    return false;
  }

  // 过滤掉 SPS/PPS NAL unit（双重保护）
  std::vector<uint8_t> filtered_avcc_data;
  size_t pos = 0;
  size_t filtered_nalu_count = 0;
  
  while (pos < cached_access_unit_->avcc_data.size()) {
    if (pos + 4 > cached_access_unit_->avcc_data.size()) {
      break;
    }
    
    // 读取 NAL unit 大小
    uint32_t nalu_size = (cached_access_unit_->avcc_data[pos] << 24) | 
                         (cached_access_unit_->avcc_data[pos + 1] << 16) | 
                         (cached_access_unit_->avcc_data[pos + 2] << 8) | 
                         cached_access_unit_->avcc_data[pos + 3];
    
    if (nalu_size == 0 || pos + 4 + nalu_size > cached_access_unit_->avcc_data.size()) {
      break;
    }
    
    // 检查 NAL unit 类型
    if (pos + 4 < cached_access_unit_->avcc_data.size()) {
      uint8_t nal_type = cached_access_unit_->avcc_data[pos + 4] & 0x1F;
      
      // 跳过 SPS/PPS
      if (nal_type == 7 || nal_type == 8) {
        pos += 4 + nalu_size;
        continue;
      }
      
      // 跳过数据分区类型（type 2, 3, 4），FFmpeg 不支持
      if (nal_type == 2 || nal_type == 3 || nal_type == 4) {
        pos += 4 + nalu_size;
        continue;
      }
      
      // 跳过无效的 NAL unit
      if (nal_type == 0 || (nal_type > 23 && nal_type != 24 && nal_type != 28)) {
        pos += 4 + nalu_size;
        continue;
      }
    }
    
    // 添加有效的 NAL unit
    filtered_avcc_data.insert(filtered_avcc_data.end(), 
                             cached_access_unit_->avcc_data.begin() + pos,
                             cached_access_unit_->avcc_data.begin() + pos + 4 + nalu_size);
    filtered_nalu_count++;
    pos += 4 + nalu_size;
  }
  
  if (filtered_avcc_data.empty()) {
    spdlog::warn("[W2R_DEBUG] FileRecorder::WriteCachedAccessUnit: No valid NAL units after filtering");
    return true;  // 没有有效数据，返回成功
  }

  // 创建 AVPacket
  AVPacket* pkt = av_packet_alloc();
  if (!pkt) {
    spdlog::error("FileRecorder: Failed to allocate AVPacket for cached access unit");
    return false;
  }

  int ret = av_new_packet(pkt, filtered_avcc_data.size());
  if (ret < 0) {
    av_packet_free(&pkt);
    spdlog::error("FileRecorder: Failed to allocate AVPacket buffer for cached access unit");
    return false;
  }
  
  memcpy(pkt->data, filtered_avcc_data.data(), filtered_avcc_data.size());
  pkt->size = filtered_avcc_data.size();
  
  // 设置时间戳（转换为 stream 的 time_base）
  AVStream* stream = format_context_->streams[video_stream_index_];
  if (!stream) {
    spdlog::error("[W2R_DEBUG] FileRecorder::WriteCachedAccessUnit: Invalid stream");
    av_packet_free(&pkt);
    return false;
  }
  
  // 【修复】直接使用毫秒时间戳，因为 time_base 是 1/1000
  // 参考 cpp_media_server 的实现：直接使用毫秒值，不进行转换
  // cached_access_unit_->timestamp_ms 是相对时间戳（相对于 video_base_timestamp_）
  int64_t pts_before = cached_access_unit_->timestamp_ms;
  pkt->pts = cached_access_unit_->timestamp_ms;
  pkt->dts = cached_access_unit_->timestamp_ms;
  
  // 调试：记录时间戳转换信息（前几个包）
  static uint32_t timestamp_log_count = 0;
  timestamp_log_count++;
  if (timestamp_log_count <= 5 || timestamp_log_count % 100 == 0) {
    spdlog::info("[W2R_DEBUG] FileRecorder::WriteCachedAccessUnit: Timestamp conversion - ms: {}, pts: {}, time_base: {}/{}", 
                 pts_before, pkt->pts, stream->time_base.num, stream->time_base.den);
  }
  
  // 设置关键帧标志
  if (cached_access_unit_->is_key) {
    pkt->flags |= AV_PKT_FLAG_KEY;
  }
  
  pkt->stream_index = video_stream_index_;

  // 推送
  ret = av_interleaved_write_frame(format_context_, pkt);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
    spdlog::error("[W2R_DEBUG] FileRecorder::WriteCachedAccessUnit: Failed to write video frame: {} (error code: {})", 
                  errbuf, ret);
    
    // 文件写入错误，直接停止录制
    recording_.store(false);
    spdlog::error("FileRecorder::WriteCachedAccessUnit: Failed to write file, stopping recording");
    
    av_packet_free(&pkt);
    return false;
  }

  // 刷新缓冲区，确保数据写入磁盘
  if (format_context_->pb) {
    avio_flush(format_context_->pb);
  }

  static uint32_t push_count = 0;
  push_count++;
  bool should_log = cached_access_unit_->is_key || (push_count % 100 == 0);
  if (should_log) {
    spdlog::debug("[W2R_DEBUG] FileRecorder::WriteCachedAccessUnit: Access unit pushed successfully #{} - pts: {}, is_key: {}, NALUs: {} (filtered: {})", 
                  push_count, cached_access_unit_->timestamp_ms, cached_access_unit_->is_key, 
                  cached_access_unit_->nalu_count, filtered_nalu_count);
  }
  
  av_packet_free(&pkt);
  return true;
}
