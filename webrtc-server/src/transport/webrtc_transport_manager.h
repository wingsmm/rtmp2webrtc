#pragma once

#include <memory>
#include <thread>
#include <unordered_set>
#include <boost/asio.hpp>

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
  
 private:  
  // 私有构造函数，确保单例模式  
  WebrtcTransportManager();  
  
  // 存储WebrtcTransport实例的集合  
  std::unordered_set<std::shared_ptr<WebrtcTransport>> webrtc_transports_;  
  
  // Boost.Asio的IO上下文，用于事件循环  
  boost::asio::io_context message_loop_;  
  
  // 使用Boost.Asio的工作保护类型，确保IO上下文在工作线程中运行  
  using work_guard_type = boost::asio::executor_work_guard<boost::asio::io_context::executor_type>;  
  work_guard_type work_guard_;  
  
  // 工作线程，用于运行IO上下文  
  std::thread work_thread_;  
};