#pragma once

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <cstdint>
#include <string_view>

#include "media/media_packet.h"
#include "transcoder/opus_transcoder.h"
#include "media/gop_cache.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
}

class RtmpPuller {
 public:
  class Observer {
   public:
    virtual void OnMediaPacketGenerated(MediaPacket::Pointer packet) = 0;
    virtual void OnMediaSouceEnd() = 0;
  };

  bool Open(std::string_view url);
  void Start();
  void Stop();

  void RegisterObserver(Observer* observer);
  void DeregisterObserver(Observer* observer);
  const std::string& Url() const;

  /**
   * @brief Get the count of video packets generated.
   * @return Number of video packets.
   */
  uint64_t GetVideoPacketCount() const;

  /**
   * @brief Get the count of audio packets generated.
   * @return Number of audio packets.
   */
  uint64_t GetAudioPacketCount() const;

  /**
   * @brief Get the total count of packets generated (video + audio).
   * @return Total number of packets.
   */
  uint64_t GetTotalPacketCount() const;

 private:
  void ReadPacket();
  static int InterruptCB(void* opaque);
  bool IsIOTimeout();
  void UpdateIOTime();
  void StreamEnd();
  void CheckNewObserver();
  const static int64_t kDefaultIOTimeoutMillis = 10 * 1000; // 10s.
  AVFormatContext* stream_context_{nullptr};
  std::string url_;
  int video_index_{-1};
  int audio_index_{-1};
  int64_t last_io_time_{-1};
  int64_t last_video_log_time_{-1};
  int64_t last_audio_log_time_{-1};
  std::shared_mutex observers_mutex_;
  std::list<Observer*> observers_;
  std::list<Observer*> new_observers_;
  bool is_first_audio_packet_{true};
  int64_t first_audio_packet_timestamp_ms_{0};
  std::thread work_thread_;
  std::atomic<bool> closed_{false};
  std::atomic<bool> stopped_{false};  // 防止Stop()被多次调用
  std::mutex stop_mutex_;  // 保护Stop()操作的互斥锁
  std::unique_ptr<OpusTranscoder> opus_transcoder_;
  AVBSFContext* bit_stream_filter_{nullptr};
  GopCache gop_cache_;
  
  // 包计数器（线程安全）
  std::atomic<uint64_t> video_packet_count_{0};
  std::atomic<uint64_t> audio_packet_count_{0};
};