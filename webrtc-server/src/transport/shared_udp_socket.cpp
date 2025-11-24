#include "shared_udp_socket.h"
#include "spdlog/spdlog.h"
#include "stun_message.h"
#include "dtls_context.h"

#include <sstream>
#include <vector>
#include <algorithm>

SharedUdpSocket& SharedUdpSocket::GetInstance() {
  static SharedUdpSocket instance;
  return instance;
}

SharedUdpSocket::SharedUdpSocket() : initialized_(false) {
}

SharedUdpSocket::~SharedUdpSocket() {
  Stop();
}

bool SharedUdpSocket::Initialize(std::string_view ip, uint16_t port) {
  if (initialized_) {
    spdlog::warn("SharedUdpSocket already initialized.");
    return true;
  }

  // 创建共享 UDP Socket
  shared_socket_.reset(new UdpSocket(io_context_, this, 5000));
  
  // 绑定到指定端口
  if (!shared_socket_->Listen(ip, port)) {
    spdlog::error("Failed to initialize SharedUdpSocket on port {}.", port);
    shared_socket_.reset();
    return false;
  }

  // 启动工作线程
  work_thread_ = std::thread([this] { io_context_.run(); });
  
  initialized_ = true;
  spdlog::info("SharedUdpSocket initialized on port {}.", port);
  return true;
}

void SharedUdpSocket::RegisterPendingClient(UdpSocket::Observer* observer) {
  std::lock_guard<std::mutex> lock(routing_table_mutex_);
  // 检查是否已存在
  auto it = std::find(pending_clients_.begin(), pending_clients_.end(), observer);
  if (it == pending_clients_.end()) {
    pending_clients_.push_back(observer);
    spdlog::info("Registered pending client: {} (total pending: {})", 
                 static_cast<void*>(observer), pending_clients_.size());
  }
}

void SharedUdpSocket::UnregisterPendingClient(UdpSocket::Observer* observer) {
  std::lock_guard<std::mutex> lock(routing_table_mutex_);
  auto it = std::find(pending_clients_.begin(), pending_clients_.end(), observer);
  if (it != pending_clients_.end()) {
    pending_clients_.erase(it);
    spdlog::info("Unregistered pending client: {} (remaining pending: {})", 
                 static_cast<void*>(observer), pending_clients_.size());
  }
}

void SharedUdpSocket::RegisterClient(const udp::endpoint& remote_ep, UdpSocket::Observer* observer) {
  std::lock_guard<std::mutex> lock(routing_table_mutex_);
  std::string key = EndpointToKey(remote_ep);
  routing_table_[key] = observer;
  // 从等待列表中移除（如果存在）
  auto it = std::find(pending_clients_.begin(), pending_clients_.end(), observer);
  if (it != pending_clients_.end()) {
    pending_clients_.erase(it);
  }
  spdlog::info("Registered client: {} -> {} (total clients: {}, remaining pending: {})", 
               key, static_cast<void*>(observer), routing_table_.size(), pending_clients_.size());
}

void SharedUdpSocket::UnregisterClient(const udp::endpoint& remote_ep) {
  std::lock_guard<std::mutex> lock(routing_table_mutex_);
  std::string key = EndpointToKey(remote_ep);
  auto it = routing_table_.find(key);
  
  if (it != routing_table_.end()) {
    routing_table_.erase(it);
    spdlog::info("Unregistered client: {} (remaining clients: {})", key, routing_table_.size());
  } else {
    spdlog::warn("Client {} not found in routing table", key);
  }
}

void SharedUdpSocket::SendData(const uint8_t* data, size_t len, const udp::endpoint& endpoint) {
  if (!initialized_ || !shared_socket_) {
    spdlog::error("SharedUdpSocket not initialized.");
    return;
  }
  
  // 复制数据并 post 到 SharedUdpSocket 的 io_context 线程
  // 避免跨线程访问 send_queue_ 导致竞态条件
  std::vector<uint8_t> data_copy(data, data + len);
  udp::endpoint ep_copy = endpoint;
  
  io_context_.post([this, data_copy = std::move(data_copy), ep_copy]() mutable {
    if (shared_socket_) {
      shared_socket_->SendData(data_copy.data(), data_copy.size(), const_cast<udp::endpoint*>(&ep_copy));
    }
  });
}

uint16_t SharedUdpSocket::GetListeningPort() const {
  if (!initialized_ || !shared_socket_) {
    return 0;
  }
  return shared_socket_->GetListeningPort();
}

void SharedUdpSocket::Stop() {
  if (!initialized_) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(routing_table_mutex_);
    routing_table_.clear();
    pending_clients_.clear();
  }

  if (shared_socket_) {
    shared_socket_->Close();
    shared_socket_.reset();
  }

  io_context_.stop();
  if (work_thread_.joinable()) {
    work_thread_.join();
  }

  initialized_ = false;
  spdlog::info("SharedUdpSocket stopped.");
}

void SharedUdpSocket::OnUdpSocketDataReceive(uint8_t* data, size_t len, udp::endpoint* remote_ep) {
  // spdlog::info("SharedUdpSocket: received {} bytes from {}:{}", 
  //              len, remote_ep->address().to_string(), remote_ep->port());
  
  std::lock_guard<std::mutex> lock(routing_table_mutex_);
  std::string key = EndpointToKey(*remote_ep);
  auto it = routing_table_.find(key);
  if (it != routing_table_.end()) {
    // 精确匹配：路由到对应的客户端
    // spdlog::debug("Routing to registered client: {}", key);
    it->second->OnUdpSocketDataReceive(data, len, remote_ep);
  } else {
    // 未注册的客户端，可能是新的 ICE 连接
    bool is_stun = StunMessage::IsStun(data, len);
    spdlog::info("Unregistered client {}: isSTUN={}, pending={}, registered={}", 
                 key, is_stun, pending_clients_.size(), routing_table_.size());
    
    if (is_stun) {
      // STUN 消息：先路由到等待注册的客户端，再路由到已注册的客户端
      bool routed = false;
      // 1. 路由到等待注册的客户端（让它们注册endpoint）
      if (!pending_clients_.empty()) {
        for (auto* observer : pending_clients_) {
          observer->OnUdpSocketDataReceive(data, len, remote_ep);
        }
        routed = true;
        spdlog::debug("Routed STUN message from {} to {} pending client(s)", 
                      key, pending_clients_.size());
      }
      // 2. 路由到已注册的客户端（可能endpoint改变了）
      if (!routing_table_.empty()) {
        for (const auto& pair : routing_table_) {
          pair.second->OnUdpSocketDataReceive(data, len, remote_ep);
        }
        routed = true;
        spdlog::debug("Routed STUN message from {} to {} registered client(s)", 
                      key, routing_table_.size());
      }
      if (!routed) {
        spdlog::warn("Received STUN message from {}, but no clients found (pending: {}, registered: {})", 
                     key, pending_clients_.size(), routing_table_.size());
      }
    } else if (DtlsContext::IsDtls(data, len)) {
      // DTLS 数据包：路由到所有客户端（等待和已注册）
      bool routed = false;
      if (!pending_clients_.empty()) {
        for (auto* observer : pending_clients_) {
          observer->OnUdpSocketDataReceive(data, len, remote_ep);
        }
        routed = true;
      }
      if (!routing_table_.empty()) {
        for (const auto& pair : routing_table_) {
          pair.second->OnUdpSocketDataReceive(data, len, remote_ep);
        }
        routed = true;
      }
      if (!routed) {
        spdlog::warn("Received DTLS message from {}, but no clients found", key);
      }
    } else {
      spdlog::debug("Received data from unregistered client: {}", key);
    }
  }
}

void SharedUdpSocket::OnUdpSocketError() {
  spdlog::error("SharedUdpSocket error occurred.");
}

std::string SharedUdpSocket::EndpointToKey(const udp::endpoint& ep) {
  std::ostringstream oss;
  oss << ep.address().to_string() << ":" << ep.port();
  return oss.str();
}

