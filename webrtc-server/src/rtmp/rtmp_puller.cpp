#include "rtmp_puller.h"

#include <cassert>

#include "core/byte_buffer.h"
#include "core/utils.h"
#include "spdlog/spdlog.h"
#include "config/server_config.h"
#include "media/media_packet_pool.h"

bool RtmpPuller::IsIOTimeout() {
  int64_t io_time = TimeMillis() - last_io_time_;
  int64_t timeout_millis = ServerConfig::GetInstance().GetRtmpTimeout() * 1000;
  return !closed_ ? io_time > timeout_millis : true;
}

void RtmpPuller::UpdateIOTime() {
  last_io_time_ = TimeMillis();
}

int RtmpPuller::InterruptCB(void* opaque) {
  if (opaque) {
    bool timeout = static_cast<RtmpPuller*>(opaque)->IsIOTimeout();
    if (timeout)
      spdlog::debug("Detect io timeout.");
    return timeout;
  } 
  else {
    return false;
  }
}

bool RtmpPuller::Open(std::string_view url) {
  int ret = -1;
  if (url.size() < 7 || url.substr(0, 7) != "rtmp://")
    return false;

  // 重置停止标志，允许重新打开
  stopped_ = false;
  closed_ = false;
  
  // 从配置中读取 GOP 缓存最大大小并设置
  size_t max_cache_size = ServerConfig::GetInstance().GetGopCacheMaxSize();
  gop_cache_.SetMaxCacheSize(max_cache_size);
  spdlog::debug("GopCache: max cache size set to {} packets", max_cache_size);

  ScopeGuard guard([this] {
    Stop();
  });

  stream_context_ = avformat_alloc_context();
  if (!stream_context_)
    return false;
  stream_context_->interrupt_callback.callback = &RtmpPuller::InterruptCB;
  stream_context_->interrupt_callback.opaque = this;
  UpdateIOTime();
  std::string url_str(url);
  ret = avformat_open_input(&stream_context_, url_str.c_str(), nullptr, nullptr);

  if (ret < 0) {
    spdlog::error("Open address {} fail.", url_str);
    return false;
  }

  UpdateIOTime();
  ret = avformat_find_stream_info(stream_context_, nullptr);

  if (ret < 0) {
    spdlog::error("Failed to find stream information.");
    return false;
  }

  for (uint32_t i = 0; i < stream_context_->nb_streams; ++i) {
    AVCodecParameters* codec_parameters = stream_context_->streams[i]->codecpar;
    if (codec_parameters->codec_type == AVMEDIA_TYPE_VIDEO) {
      if (codec_parameters->codec_id != AV_CODEC_ID_H264) {
        spdlog::error("Only H264 codec is supported.");
        return false;
      }
      video_index_ = i;
    }
    if (codec_parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
      audio_index_ = i;
    }
  }

  if (video_index_ == -1) {
    spdlog::error("Stream must contain video track.");
    return false;
  }
  
  // 音频是可选的，如果没有音频，audio_index_ 保持为 -1
  if (audio_index_ == -1) {
    spdlog::info("Stream contains only video (no audio track).");
  }

  if (av_bsf_list_parse_str("h264_mp4toannexb,dump_extra=freq=keyframe", &bit_stream_filter_) < 0)
    return false;

  if (avcodec_parameters_copy(bit_stream_filter_->par_in
    , stream_context_->streams[video_index_]->codecpar) < 0)
    return false;
  if (av_bsf_init(bit_stream_filter_) < 0)
    return false;

  url_ = std::string(url);
  guard.Dismiss();
  spdlog::info("MediaSource opened successfully: {}, video_index={}, audio_index={}", 
               url_, video_index_, audio_index_);
  return true;
}

const std::string& RtmpPuller::Url() const {
  return url_;
}

void RtmpPuller::RegisterObserver(Observer* observer) {
  bool need_reopen = false;
  bool need_restart = false;
  {
    std::unique_lock<std::shared_mutex> guard(observers_mutex_);
    
    // 检查是否需要重新打开流（如果stream_context_已经被关闭）
    if (stream_context_ == nullptr && !url_.empty()) {
      need_reopen = true;
      closed_ = false;  // 重置closed_标志以允许重新打开
    }
    // 检查是否需要重新启动拉流线程（如果之前因为observers为空而停止，但stream_context_还存在且线程已结束）
    else if (closed_ && stream_context_ != nullptr && !work_thread_.joinable()) {
      need_restart = true;
      closed_ = false;  // 重置closed_标志以允许重新启动
    }
    
    if (!ServerConfig::GetInstance().GetEnableGopCache()) {
      auto result = std::find(observers_.begin(), observers_.end(), observer);
      if (result == observers_.end())
        observers_.push_back(observer);
    } else {
      auto result = std::find(new_observers_.begin(), new_observers_.end(), observer);
      if (result == new_observers_.end())
        new_observers_.push_back(observer);
    }
  }
  
  // 如果需要重新打开流，先打开再启动
  if (need_reopen) {
    spdlog::info("MediaSource: Reopening stream due to new observer: {}", url_);
    if (Open(url_)) {
      Start();
    } else {
      spdlog::error("MediaSource: Failed to reopen stream: {}", url_);
    }
  }
  // 如果需要重新启动，启动新的拉流线程
  else if (need_restart) {
    spdlog::info("MediaSource: Restarting stream due to new observer: {}", url_);
    Start();
  }
}

void RtmpPuller::CheckNewObserver() {
  std::unique_lock<std::shared_mutex> guard(observers_mutex_);
  auto cached_packets = gop_cache_.GetCachedPackets();
  size_t cache_size = cached_packets.size();

  for (auto iter : new_observers_) {
    if (cache_size > 0) {
      spdlog::debug("GopCache: sending {} cached packets to new observer", cache_size);
    }
    for (auto packet : cached_packets) {
      iter->OnMediaPacketGenerated(packet);
    }
    auto result = std::find(observers_.begin(), observers_.end(), iter);
    if (result == observers_.end())
      observers_.push_back(iter);
  }
  new_observers_.clear();
}

void RtmpPuller::DeregisterObserver(Observer* observer) {
  bool should_stop = false;
  {
    std::unique_lock<std::shared_mutex> guard(observers_mutex_);
    auto result = std::find(observers_.begin(), observers_.end(), observer);
    if (result != observers_.end())
      observers_.erase(result);
    if (ServerConfig::GetInstance().GetEnableGopCache()) {
      auto result = std::find(new_observers_.begin(), new_observers_.end(), observer);
      if (result != new_observers_.end())
        new_observers_.erase(result);
    }
    
    // 检查移除后是否所有观察者都断开了，如果是则停止拉流（无论GOP缓存是否启用）
    if (observers_.empty() && new_observers_.empty()) {
      should_stop = true;
    }
  }
  
  if (should_stop) {
    spdlog::info("MediaSource: All observers disconnected, stopping stream to save resources: {}", url_);
    Stop();  // 调用Stop()来完全关闭流，包括关闭stream_context_
  }
}

void RtmpPuller::Stop() {
  // 使用原子标志和互斥锁防止多次调用
  bool expected = false;
  if (!stopped_.compare_exchange_strong(expected, true)) {
    // 已经停止，直接返回
    return;
  }
  
  std::lock_guard<std::mutex> lock(stop_mutex_);
  
  closed_ = true;
  if (work_thread_.joinable())
    work_thread_.join();

  if (stream_context_) {
    avformat_close_input(&stream_context_);
    stream_context_ = nullptr;  // 确保指针被清空
  }
  if (bit_stream_filter_) {
    av_bsf_free(&bit_stream_filter_);
    bit_stream_filter_ = nullptr;  // 确保指针被清空
  }
  
  // 重置 opus_transcoder_，因为它可能持有已释放的 codecpar 指针
  opus_transcoder_.reset();
  
  // 重置音频相关状态
  is_first_audio_packet_ = true;
  first_audio_packet_timestamp_ms_ = 0;
  
  // 重置日志时间戳
  last_video_log_time_ = -1;
  last_audio_log_time_ = -1;
}

void RtmpPuller::Start() {
  spdlog::info("MediaSource started reading packets from: {}", url_);
  work_thread_ = std::thread(&RtmpPuller::ReadPacket, this);
}

void RtmpPuller::StreamEnd() {
  std::unique_lock<std::shared_mutex> guard(observers_mutex_);
  for (auto observer : observers_)
    observer->OnMediaSouceEnd();
}

void RtmpPuller::ReadPacket() {
  AVPacket packet;
  int video_packet_count = 0;
  int audio_packet_count = 0;
  
  // 初始化日志时间戳
  last_video_log_time_ = -1;
  last_audio_log_time_ = -1;

  spdlog::info("MediaSource ReadPacket thread started for: {}", url_);

  while (!closed_) {
    if (ServerConfig::GetInstance().GetEnableGopCache())
      CheckNewObserver();
    UpdateIOTime();
    if (av_read_frame(stream_context_, &packet) < 0) {
      spdlog::warn("MediaSource ReadPacket: av_read_frame failed, stream may have ended");
      StreamEnd();
      return;
    }

    if (packet.stream_index == video_index_) {
      if (bit_stream_filter_) {
        if (av_bsf_send_packet(bit_stream_filter_, &packet) < 0) {
          StreamEnd();
          return;
        }

        if (av_bsf_receive_packet(bit_stream_filter_, &packet) < 0) {
          StreamEnd();
          return;
        }
      }

      auto p = MediaPacketPool::GetInstance().Acquire(&packet);
      p->PacketType(MediaPacket::Type::kVideo);
      video_packet_count++;
      video_packet_count_++;
      // 基于时间间隔而非包数量控制日志频率
      int64_t current_time = TimeMillis();
      int sampling_interval_ms = ServerConfig::GetInstance().GetLogSamplingInterval() * 1000;
      if (last_video_log_time_ < 0 || (current_time - last_video_log_time_) >= sampling_interval_ms) {
        spdlog::debug("MediaSource: read {} video packets, observers={}", 
                      video_packet_count, observers_.size());
        last_video_log_time_ = current_time;
      }
      std::shared_lock<std::shared_mutex> guard(observers_mutex_);
      for (auto observer : observers_)
        observer->OnMediaPacketGenerated(p);
      if (ServerConfig::GetInstance().GetEnableGopCache())
        gop_cache_.AddPacket(p);
    } else if (packet.stream_index == audio_index_) {
      if (is_first_audio_packet_) {
        first_audio_packet_timestamp_ms_ = packet.pts;
        is_first_audio_packet_ = false;
      }
      if (!opus_transcoder_) {
        opus_transcoder_.reset(new OpusTranscoder);
        opus_transcoder_->Open(
            stream_context_->streams[audio_index_]->codecpar);
        opus_transcoder_->RegisterTranscodeCallback([&](AVPacket* pkt) {
          if (pkt) {
            pkt->pts += first_audio_packet_timestamp_ms_;
            pkt->dts = pkt->pts;
          }
          auto p = MediaPacketPool::GetInstance().Acquire(pkt);
          p->PacketType(MediaPacket::Type::kAudio);
          audio_packet_count++;
          audio_packet_count_++;
          // 基于时间间隔而非包数量控制日志频率
          int64_t current_time = TimeMillis();
          int sampling_interval_ms = ServerConfig::GetInstance().GetLogSamplingInterval() * 1000;
          if (last_audio_log_time_ < 0 || (current_time - last_audio_log_time_) >= sampling_interval_ms) {
            spdlog::debug("MediaSource: transcoded {} audio packets, observers={}", 
                          audio_packet_count, observers_.size());
            last_audio_log_time_ = current_time;
          }
          std::shared_lock<std::shared_mutex> guard(observers_mutex_);
          for (auto observer : observers_)
            observer->OnMediaPacketGenerated(p);
            if (ServerConfig::GetInstance().GetEnableGopCache())
              gop_cache_.AddPacket(p);
        });
      }
      opus_transcoder_->Transcode(&packet);
    }
    av_packet_unref(&packet);
  }
}

uint64_t RtmpPuller::GetVideoPacketCount() const {
  return video_packet_count_.load();
}

uint64_t RtmpPuller::GetAudioPacketCount() const {
  return audio_packet_count_.load();
}

uint64_t RtmpPuller::GetTotalPacketCount() const {
  return video_packet_count_.load() + audio_packet_count_.load();
}