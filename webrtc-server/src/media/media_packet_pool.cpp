#include "media_packet_pool.h"

MediaPacketPool& MediaPacketPool::GetInstance() {
  static MediaPacketPool pool;
  return pool;
}

MediaPacket::Pointer MediaPacketPool::Acquire(AVPacket* pkt) {
  std::lock_guard<std::mutex> lock(mutex_);
  
  std::unique_ptr<MediaPacket> packet;
  if (!pool_.empty()) {
    packet = std::move(pool_.front());
    pool_.pop();
    packet->Reset(pkt);
  } else {
    packet = std::make_unique<MediaPacket>(pkt);
  }
  
  MediaPacket* raw_ptr = packet.release();
  return MediaPacket::Pointer(raw_ptr, [this](MediaPacket* p) {
    Release(p);
  });
}

void MediaPacketPool::Release(MediaPacket* packet) {
  if (!packet) {
    return;
  }
  
  std::lock_guard<std::mutex> lock(mutex_);
  
  if (pool_.size() < max_pool_size_) {
    std::unique_ptr<MediaPacket> ptr(packet);
    pool_.push(std::move(ptr));
  } else {
    delete packet;
  }
}

void MediaPacketPool::SetMaxPoolSize(size_t max_size) {
  std::lock_guard<std::mutex> lock(mutex_);
  max_pool_size_ = max_size;
}

