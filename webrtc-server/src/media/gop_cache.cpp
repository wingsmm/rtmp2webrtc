#include "gop_cache.h"
#include "spdlog/spdlog.h"

void GopCache::AddPacket(MediaPacket::Pointer pkt) {
  if (!pkt)
    return;

  // 遇到关键帧时清空缓存（开始新的 GOP）
  if (pkt->PacketType() == MediaPacket::Type::kVideo 
    && pkt->IsKey()) {
    cached_packets_.clear();
  }
  
  // 添加新包
  cached_packets_.push_back(pkt);
  
  // 如果超过最大缓存大小，删除最旧的包（FIFO 淘汰策略）
  // 这是正常的缓存管理行为，不需要打印日志（避免日志刷屏）
  while (cached_packets_.size() > max_cache_size_) {
    cached_packets_.pop_front();
  }
}

std::list<MediaPacket::Pointer> GopCache::GetCachedPackets() {
  return cached_packets_;
}