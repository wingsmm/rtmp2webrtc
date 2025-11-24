#pragma once

#include <asio.hpp>
#include <mutex>
#include <unordered_map>
#include <memory>
#include <string_view>
#include <thread>

#include "udp_socket.h"

using udp = asio::ip::udp;

/**
 * @brief 全局共享 UDP Socket 管理器
 * 
 * 用于端口复用模式：所有客户端共享同一个 UDP socket 和端口
 * 通过目标地址（remote_endpoint）区分不同客户端
 */
class SharedUdpSocket : public UdpSocket::Observer {
 public:
  // 获取单例实例
  static SharedUdpSocket& GetInstance();

  // 初始化共享 socket（绑定指定端口）
  bool Initialize(std::string_view ip, uint16_t port);

  // 注册等待中的客户端（在收到第一个数据包前，用于路由初始STUN消息）
  void RegisterPendingClient(UdpSocket::Observer* observer);

  // 注销等待中的客户端
  void UnregisterPendingClient(UdpSocket::Observer* observer);

  // 注册客户端（将 remote_endpoint 映射到 WebrtcTransport）
  void RegisterClient(const udp::endpoint& remote_ep, UdpSocket::Observer* observer);

  // 注销客户端
  void UnregisterClient(const udp::endpoint& remote_ep);

  // 发送数据到指定客户端
  void SendData(const uint8_t* data, size_t len, const udp::endpoint& endpoint);

  // 获取监听端口
  uint16_t GetListeningPort() const;

  // 停止并清理
  void Stop();

 private:
  SharedUdpSocket();
  ~SharedUdpSocket();

  // 禁止拷贝和赋值
  SharedUdpSocket(const SharedUdpSocket&) = delete;
  SharedUdpSocket& operator=(const SharedUdpSocket&) = delete;

  // 实现 UdpSocket::Observer 接口
  void OnUdpSocketDataReceive(uint8_t* data, size_t len, udp::endpoint* remote_ep) override;
  void OnUdpSocketError() override;

  // 路由表：remote_endpoint -> Observer*
  std::unordered_map<std::string, UdpSocket::Observer*> routing_table_;
  // 等待注册的客户端列表（用于路由初始STUN消息）
  std::vector<UdpSocket::Observer*> pending_clients_;
  std::mutex routing_table_mutex_;

  // 共享 UDP Socket
  std::unique_ptr<UdpSocket> shared_socket_;
  
  // IO Context 和工作线程
  asio::io_context io_context_;
  std::thread work_thread_;
  bool initialized_;
  
  // 将 endpoint 转换为字符串键
  static std::string EndpointToKey(const udp::endpoint& ep);
};

