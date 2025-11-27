#pragma once

#include <atomic>
#include <memory>
#include <thread>
#include <unordered_set>
#include <asio.hpp>
#include <cstdint>

#include "webrtc_transport.h"

/**
 * @brief Manage all webrtc transports.
 *
 */
class WebrtcTransportManager {  
 public:  
  // 获取类的单例引用  
  static WebrtcTransportManager& GetInstance();  
  
  // 启动WebrtcTransportManager  
  void Start();  
  
  // 停止WebrtcTransportManager  
  void Stop();  
  
  // 添加一个WebrtcTransport实例  
  void Add(std::shared_ptr<WebrtcTransport> webrtc_transport);  
  
  // 移除一个WebrtcTransport实例  
  void Remove(std::shared_ptr<WebrtcTransport> webrtc_transport);  
  
  /**
   * @brief Get the count of active clients.
   * @return Number of active WebRTC clients.
   */
  size_t GetActiveClientCount() const;

  /**
   * @brief Get the total count of RTP packets sent by all clients.
   * @return Total number of RTP packets.
   */
  uint64_t GetTotalRtpPacketCount();

  /**
   * @brief Get the average delay across all clients.
   * @return Average delay in milliseconds, or 0 if no samples.
   */
  uint64_t GetAverageDelayMs();
  
  /**
   * @brief Get detailed statistics for all connections.
   * @return Vector of connection statistics.
   */
  std::vector<WebrtcTransport::ConnectionStatistics> GetAllConnectionStatistics();
  
 private:  
  // 私有构造函数，确保单例模式  
  WebrtcTransportManager();  
  
  // 存储WebrtcTransport实例的集合  
  std::unordered_set<std::shared_ptr<WebrtcTransport>> webrtc_transports_;  
  
  // 活跃客户端数量计数器（线程安全）
  std::atomic<size_t> active_client_count_{0};
  
  // Asio的IO上下文，用于事件循环  
  asio::io_context message_loop_;  
  
  // 使用Asio的工作保护类型，确保IO上下文在工作线程中运行  
  using work_guard_type = asio::executor_work_guard<asio::io_context::executor_type>;  
  work_guard_type work_guard_;  
  
  // 工作线程，用于运行IO上下文  
  std::thread work_thread_;  
};