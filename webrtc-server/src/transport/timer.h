#pragma once

#include <asio.hpp>
#include <memory>
#include <thread>

class Timer {
 public:
  class Listener {
   public:
    virtual ~Listener() = default;
    virtual void OnTimerTimeout() = 0;
  };

 public:
  Timer(asio::io_context& io_context, Listener* listener);
  Timer& operator=(const Timer&) = delete;
  Timer(const Timer&) = delete;
  ~Timer();

  void AsyncWait(uint64_t timeout);

 private:
  void OnTimeout(const asio::error_code& ec);
  asio::io_context& io_context_;
  std::unique_ptr<asio::steady_timer> timer_;
  Listener* listener_;
};