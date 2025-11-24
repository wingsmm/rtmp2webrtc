#pragma once

#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <cstddef>
#include <asio.hpp>
#include <memory>
#include <string_view>

using udp = asio::ip::udp;

class UdpSocket {
 public:
  class Observer {
   public:
    virtual ~Observer() = default;
    virtual void OnUdpSocketDataReceive(uint8_t* data,
                                 size_t len,
                                 udp::endpoint* remote_ep) = 0;
    virtual void OnUdpSocketError() = 0;
  };

  UdpSocket(asio::io_context& io_context,
            Observer* listener,
            size_t init_receive_buffer_size);
  UdpSocket& operator=(const UdpSocket&) = delete;
  UdpSocket(const UdpSocket&) = delete;
  ~UdpSocket();

  void SetMinMaxPort(uint16_t min, uint16_t max);
  bool Listen(std::string_view ip);
  bool Listen(std::string_view ip, uint16_t port);
  void SendData(const uint8_t*, size_t len, udp::endpoint* endpoint);
  unsigned short GetListeningPort();
  void Close();

 private:
  struct UdpMessage {
    std::shared_ptr<uint8_t[]> buffer;
    size_t length;
    udp::endpoint endpoint;
  };

  void DoSend();
  void StartReceive();
  void HandSend(const asio::error_code& ec, size_t bytes);
  void HandleReceive(const asio::error_code&, size_t bytes);
  size_t init_receive_buffer_size_;
  std::unique_ptr<udp::socket> socket_;
  udp::endpoint remote_endpoint_;
  bool is_closing_;
  Observer* listener_;
  UdpMessage receive_data_;
  std::queue<UdpMessage> send_queue_;
  asio::io_context& io_context_;
  uint16_t max_port_;
  uint16_t min_port_;
};