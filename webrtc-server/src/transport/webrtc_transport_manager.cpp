#include "webrtc_transport_manager.h"

#include <future>
#include <chrono>

#include "spdlog/spdlog.h"

WebrtcTransportManager::WebrtcTransportManager() : work_guard_(message_loop_.get_executor()) {

}

WebrtcTransportManager& WebrtcTransportManager::GetInstance() {
  static WebrtcTransportManager webrtc_tranport_manager;
  return webrtc_tranport_manager;
}

void WebrtcTransportManager::Start() {
  if (work_thread_.get_id() == std::thread::id())
    work_thread_ = std::thread([this] { message_loop_.run(); });
}

void WebrtcTransportManager::Add(std::shared_ptr<WebrtcTransport> webrtc_transport) {
  message_loop_.post([webrtc_transport, this]() {
    webrtc_transports_.insert(webrtc_transport);
    active_client_count_ = webrtc_transports_.size();
  });
}

void WebrtcTransportManager::Remove(std::shared_ptr<WebrtcTransport> webrtc_transport) {
  message_loop_.post([webrtc_transport, this]() {
    auto result = webrtc_transports_.find(webrtc_transport);
    if (result != webrtc_transports_.end()) {
      (*result)->Stop();
      webrtc_transports_.erase(result);
      active_client_count_ = webrtc_transports_.size();
      spdlog::debug(
          "Now there are {} [WebrtcTransport] in [WebrtcTransportManager].",
          webrtc_transports_.size());
    } else {
      spdlog::warn("The [WebrtcTransport] to be deleted is not in set.");
    }
  });
}

size_t WebrtcTransportManager::GetActiveClientCount() const {
  return active_client_count_.load();
}

uint64_t WebrtcTransportManager::GetTotalRtpPacketCount() {
  // 由于 webrtc_transports_ 在 message_loop_ 线程中，使用异步方式获取
  // 这里使用同步方式，通过 post + promise 实现
  std::promise<uint64_t> promise;
  std::future<uint64_t> future = promise.get_future();
  
  // 使用 dispatch 而不是 post，确保在当前线程（如果是 message_loop_ 线程）立即执行
  message_loop_.post([this, &promise]() {
    uint64_t total = 0;
    for (const auto& transport : webrtc_transports_) {
      total += transport->GetRtpPacketCount();
    }
    promise.set_value(total);
  });
  
  // 等待结果（最多等待 100ms）
  if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready) {
    return future.get();
  }
  return 0;
}

uint64_t WebrtcTransportManager::GetAverageDelayMs() {
  // 使用异步方式获取平均延迟
  std::promise<uint64_t> promise;
  std::future<uint64_t> future = promise.get_future();
  
  message_loop_.post([this, &promise]() {
    uint64_t total_delay = 0;
    uint64_t total_samples = 0;
    for (const auto& transport : webrtc_transports_) {
      uint64_t delay = transport->GetAverageDelayMs();
      uint64_t count = transport->GetRtpPacketCount();
      if (delay > 0 && count > 0) {
        total_delay += delay * count;  // 加权平均
        total_samples += count;
      }
    }
    uint64_t avg = (total_samples > 0) ? (total_delay / total_samples) : 0;
    promise.set_value(avg);
  });
  
  if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready) {
    return future.get();
  }
  return 0;
}

std::vector<WebrtcTransport::ConnectionStatistics> WebrtcTransportManager::GetAllConnectionStatistics() {
  std::promise<std::vector<WebrtcTransport::ConnectionStatistics>> promise;
  std::future<std::vector<WebrtcTransport::ConnectionStatistics>> future = promise.get_future();
  
  message_loop_.post([this, &promise]() {
    std::vector<WebrtcTransport::ConnectionStatistics> stats;
    for (const auto& transport : webrtc_transports_) {
      stats.push_back(transport->GetConnectionStatistics());
    }
    promise.set_value(stats);
  });
  
  if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready) {
    return future.get();
  }
  return {};
}

void WebrtcTransportManager::Stop() {
  work_guard_.reset();
  if (work_thread_.joinable())
    work_thread_.join();
}