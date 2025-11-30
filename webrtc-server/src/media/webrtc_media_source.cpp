#include "webrtc_media_source.h"

#include "spdlog/spdlog.h"
#include "transport/webrtc_transport.h"
#include "server_config.h"

#include <chrono>
#include <thread>

WebrtcMediaSource::WebrtcMediaSource(const std::string& stream_id)
    : stream_id_(stream_id) {
  // webrtc2webrtc 中继模式：直接转发，不使用 GOP 缓存
  // 参考：xrtc 的实现方式，直接转发媒体包给所有观察者
}

WebrtcMediaSource::~WebrtcMediaSource() {
  // 清理所有观察者
  {
    std::unique_lock<std::shared_mutex> lock(observers_mutex_);
    for (auto* observer : observers_) {
      observer->OnMediaSourceEnd();
    }
    observers_.clear();
  }
  
  {
    std::unique_lock<std::shared_mutex> lock(rtp_observers_mutex_);
    for (auto* observer : rtp_observers_) {
      observer->OnMediaSourceEnd();
    }
    rtp_observers_.clear();
  }
}

void WebrtcMediaSource::SetPublisher(std::shared_ptr<WebrtcTransport> publisher) {
  publisher_ = publisher;
  spdlog::info("WebrtcMediaSource: Publisher set for stream: {}", stream_id_);
}

bool WebrtcMediaSource::HasPublisher() const {
  return !publisher_.expired();
}

void WebrtcMediaSource::RegisterObserver(Observer* observer) {
  if (!observer) {
    return;
  }

  std::unique_lock<std::shared_mutex> lock(observers_mutex_);
  auto it = std::find(observers_.begin(), observers_.end(), observer);
  if (it == observers_.end()) {
    // webrtc2webrtc 中继模式：直接加入观察者列表，不使用 GOP 缓存
    observers_.push_back(observer);
    spdlog::info("WebrtcMediaSource: Observer registered, total observers: {}", observers_.size());
  }
}

void WebrtcMediaSource::DeregisterObserver(Observer* observer) {
  if (!observer) {
    return;
  }

  std::unique_lock<std::shared_mutex> lock(observers_mutex_);
  auto it = std::find(observers_.begin(), observers_.end(), observer);
  if (it != observers_.end()) {
    observers_.erase(it);
    spdlog::info("WebrtcMediaSource: Observer deregistered, remaining observers: {}", observers_.size());
  }
}

void WebrtcMediaSource::RegisterRtpObserver(RtpObserver* observer) {
  if (!observer) {
    return;
  }

  std::unique_lock<std::shared_mutex> lock(rtp_observers_mutex_);
  auto it = std::find(rtp_observers_.begin(), rtp_observers_.end(), observer);
  if (it == rtp_observers_.end()) {
    rtp_observers_.push_back(observer);
    spdlog::info("[W2R_RELAY] WebrtcMediaSource: RTP observer registered, total RTP observers: {}", rtp_observers_.size());
  }
}

void WebrtcMediaSource::DeregisterRtpObserver(RtpObserver* observer) {
  if (!observer) {
    return;
  }

  std::unique_lock<std::shared_mutex> lock(rtp_observers_mutex_);
  auto it = std::find(rtp_observers_.begin(), rtp_observers_.end(), observer);
  if (it != rtp_observers_.end()) {
    rtp_observers_.erase(it);
    spdlog::info("[W2R_RELAY] WebrtcMediaSource: RTP observer deregistered, remaining RTP observers: {}", rtp_observers_.size());
  }
}

void WebrtcMediaSource::OnMediaPacket(MediaPacket::Pointer packet) {
  if (!packet) {
    return;
  }

  // 更新包计数
  if (packet->PacketType() == MediaPacket::Type::kVideo) {
    video_packet_count_++;
    // 每 100 个视频包打印一次日志
    if (video_packet_count_ % 100 == 0) {
      spdlog::debug("WebrtcMediaSource: Received {} video packets, forwarding to {} observers", 
                    video_packet_count_.load(), observers_.size());
    }
  } else if (packet->PacketType() == MediaPacket::Type::kAudio) {
    audio_packet_count_++;
    // 每 1000 个音频包打印一次日志
    if (audio_packet_count_ % 1000 == 0) {
      spdlog::debug("WebrtcMediaSource: Received {} audio packets, forwarding to {} observers", 
                    audio_packet_count_.load(), observers_.size());
    }
  }

  // webrtc2webrtc 中继模式：直接转发，不使用 GOP 缓存

  // 转发给所有观察者（即使没有观察者也要继续接收，保持推流端连接）
  // 使用 shared_lock 允许多个线程同时读取观察者列表
  std::shared_lock<std::shared_mutex> lock(observers_mutex_);
  // 创建观察者列表的副本，避免在回调过程中列表被修改
  std::list<Observer*> observers_copy(observers_);
  lock.unlock();  // 提前释放锁，避免在回调过程中持有锁
  
  // 在锁外调用观察者回调，避免死锁
  for (auto* observer : observers_copy) {
    try {
      // 添加日志，确认数据转发给观察者（改为 info 级别，便于调试）
      static uint32_t forward_count = 0;
      forward_count++;
      if (forward_count == 1 || forward_count <= 10 || forward_count % 100 == 0) {
        spdlog::info("[W2R_RELAY] WebrtcMediaSource: Forwarding packet #{} to {} observers (streamId: {}, type: {})", 
                      forward_count, observers_copy.size(), stream_id_,
                      packet->PacketType() == MediaPacket::Type::kVideo ? "video" : "audio");
      }
      observer->OnMediaPacketGenerated(packet);
    } catch (const std::exception& e) {
      spdlog::error("WebrtcMediaSource: Exception in observer OnMediaPacketGenerated: {}", e.what());
    }
  }
}

void WebrtcMediaSource::OnRtpPacket(const uint8_t* data, size_t size) {
  if (!data || size == 0) {
    return;
  }

  // 提前记录推流端 SSRC，供后续 viewer Answer 使用
  if (size >= 12) {
    uint32_t ssrc = (static_cast<uint32_t>(data[8]) << 24) |
                    (static_cast<uint32_t>(data[9]) << 16) |
                    (static_cast<uint32_t>(data[10]) << 8) |
                    static_cast<uint32_t>(data[11]);
    UpdatePublisherVideoSsrc(ssrc);
  }

  // webrtc2webrtc 中继模式：直接转发 RTP 包，不解包
  // 使用 shared_lock 允许多个线程同时读取观察者列表
  std::shared_lock<std::shared_mutex> lock(rtp_observers_mutex_);
  // 创建观察者列表的副本，避免在回调过程中列表被修改
  std::list<RtpObserver*> observers_copy(rtp_observers_);
  lock.unlock();  // 提前释放锁，避免在回调过程中持有锁
  
  // 在锁外调用观察者回调，避免死锁
  for (auto* observer : observers_copy) {
    try {
      static uint32_t forward_count = 0;
      forward_count++;
      if (forward_count == 1 || forward_count <= 10 || forward_count % 100 == 0) {
        spdlog::info("[W2R_RELAY] WebrtcMediaSource: Forwarding RTP packet #{} to {} RTP observers (streamId: {}, size: {})", 
                      forward_count, observers_copy.size(), stream_id_, size);
      }
      observer->OnRtpPacket(data, size);
    } catch (const std::exception& e) {
      spdlog::error("WebrtcMediaSource: Exception in RTP observer OnRtpPacket: {}", e.what());
    }
  }
}

void WebrtcMediaSource::OnMediaSourceEnd() {
  {
    std::shared_lock<std::shared_mutex> lock(observers_mutex_);
    for (auto* observer : observers_) {
      try {
        observer->OnMediaSourceEnd();
      } catch (const std::exception& e) {
        spdlog::error("WebrtcMediaSource: Exception in observer OnMediaSourceEnd: {}", e.what());
      }
    }
  }
  
  {
    std::shared_lock<std::shared_mutex> lock(rtp_observers_mutex_);
    for (auto* observer : rtp_observers_) {
      try {
        observer->OnMediaSourceEnd();
      } catch (const std::exception& e) {
        spdlog::error("WebrtcMediaSource: Exception in RTP observer OnMediaSourceEnd: {}", e.what());
      }
    }
  }
}

void WebrtcMediaSource::CheckNewObserver() {
  // webrtc2webrtc 中继模式：不使用 GOP 缓存，此方法为空实现
  // 新观察者直接加入 observers_，从下一个包开始接收
}

size_t WebrtcMediaSource::GetObserverCount() const {
  std::shared_lock<std::shared_mutex> lock(observers_mutex_);
  return observers_.size();
}

size_t WebrtcMediaSource::GetRtpObserverCount() const {
  std::shared_lock<std::shared_mutex> lock(rtp_observers_mutex_);
  return rtp_observers_.size();
}

uint32_t WebrtcMediaSource::GetPublisherVideoSsrc() const {
  return publisher_video_ssrc_.load();
}

uint32_t WebrtcMediaSource::WaitForPublisherVideoSsrc(uint32_t timeout_ms) const {
  uint32_t ssrc = publisher_video_ssrc_.load();
  if (ssrc != 0 || timeout_ms == 0) {
    return ssrc;
  }

  const auto start = std::chrono::steady_clock::now();
  constexpr uint32_t kSleepStepMs = 10;
  while (ssrc == 0) {
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    if (elapsed_ms.count() >= timeout_ms) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kSleepStepMs));
    ssrc = publisher_video_ssrc_.load();
  }
  return ssrc;
}

bool WebrtcMediaSource::RequestKeyFrameFromPublisher(const std::string& reason) {
  auto publisher = publisher_.lock();
  if (!publisher) {
    spdlog::warn("[W2R_RELAY] WebrtcMediaSource: Cannot request keyframe, publisher not available (streamId: {}, reason: {})",
                 stream_id_, reason);
    return false;
  }

  if (publisher->RequestVideoKeyFrame(reason)) {
    spdlog::info("[W2R_RELAY] WebrtcMediaSource: Requested keyframe from publisher (streamId: {}, reason: {})",
                 stream_id_, reason);
    return true;
  }

  spdlog::warn("[W2R_RELAY] WebrtcMediaSource: Failed to request keyframe from publisher (streamId: {}, reason: {})",
               stream_id_, reason);
  return false;
}

void WebrtcMediaSource::UpdatePublisherVideoSsrc(uint32_t ssrc) {
  if (ssrc == 0) {
    return;
  }

  uint32_t expected = 0;
  if (publisher_video_ssrc_.compare_exchange_strong(expected, ssrc)) {
    spdlog::info("[W2R_RELAY] WebrtcMediaSource: Captured publisher video SSRC: {} (streamId: {})",
                 ssrc, stream_id_);
  }
}

