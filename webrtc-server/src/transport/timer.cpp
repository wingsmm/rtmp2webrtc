#include "timer.h"
#include <chrono>

Timer::Timer(asio::io_context& io_context, Listener* listener)
    : io_context_{io_context},
      timer_{std::make_unique<asio::steady_timer>(io_context_)},
      listener_{listener} {}

Timer::~Timer() {
  timer_->cancel();
}

void Timer::AsyncWait(uint64_t timeout) {
  timer_->expires_after(std::chrono::milliseconds(timeout));
  timer_->async_wait(
      [this](const asio::error_code& ec) {
        OnTimeout(ec);
      });
}

void Timer::OnTimeout(const asio::error_code& ec) {
  if (!ec) {
    if (listener_)
      listener_->OnTimerTimeout();
  }
}