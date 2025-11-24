#pragma once

#include <asio.hpp>
#include "simple_http.h"
#include <cstdint>
#include <memory>

using tcp = asio::ip::tcp;

class SignalingSession : public std::enable_shared_from_this<SignalingSession> {
 public:
  // Take ownership of the stream.
  SignalingSession(tcp::socket&& socket);

  // Start the asynchronous operation.
  void Run();

 private:
  tcp::socket socket_;
  asio::streambuf buffer_;
  simple_http::Request request_;
  simple_http::Response response_;

  void HandleRequest();
  void DoRead();
  void OnRead(asio::error_code ec, std::size_t bytes_transferred);
  void OnWrite(asio::error_code ec);
  void DoClose();
};
