#pragma once

#include <memory>
#include <mutex>
#include <queue>

extern "C" {
#include <libavcodec/avcodec.h>
}

#include "media_packet.h"

class MediaPacketPool {
 public:
  static MediaPacketPool& GetInstance();

  MediaPacket::Pointer Acquire(AVPacket* pkt);
  void Release(MediaPacket* packet);

 private:
  MediaPacketPool() = default;
  ~MediaPacketPool() = default;

  std::mutex mutex_;
  std::queue<std::unique_ptr<MediaPacket>> pool_;
  static constexpr size_t kMaxPoolSize = 100;
};

