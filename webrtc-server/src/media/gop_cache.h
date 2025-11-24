#pragma once

#include <list>
#include <cstddef>

#include "media_packet.h"

class GopCache {
 public:
  GopCache() : max_cache_size_(1000) {}  // 默认最大缓存 1000 个包
  
  void AddPacket(MediaPacket::Pointer pkt);
  std::list<MediaPacket::Pointer> GetCachedPackets();
  
  // 获取当前缓存大小
  size_t GetCacheSize() const { return cached_packets_.size(); }
  
  // 设置最大缓存大小
  void SetMaxCacheSize(size_t max_size) { max_cache_size_ = max_size; }
  
  // 获取最大缓存大小
  size_t GetMaxCacheSize() const { return max_cache_size_; }

 private:
  std::list<MediaPacket::Pointer> cached_packets_;
  size_t max_cache_size_;  // 最大缓存包数量
};