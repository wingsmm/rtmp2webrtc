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
  
  // 设置最大池大小
  void SetMaxPoolSize(size_t max_size);
  
  // 获取最大池大小
  size_t GetMaxPoolSize() const { return max_pool_size_; }

 private:
  MediaPacketPool() : max_pool_size_(100) {}  // 默认最大池大小 100
  ~MediaPacketPool() = default;

  std::mutex mutex_;
  std::queue<std::unique_ptr<MediaPacket>> pool_;
  size_t max_pool_size_;  // 最大池大小（包数量）
};

