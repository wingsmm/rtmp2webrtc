#include "ice_lite.h"

#include "spdlog/spdlog.h"
#include "stun_message.h"

IceLite::IceLite(const std::string& remote_ufrag, Observer* observer)
    : local_ufrag_{random_.RandomString(4)},
      local_password_{random_.RandomString(24)},
      remote_ufrag_{remote_ufrag},
      observer_{observer} {}

void IceLite::ProcessStunMessage(uint8_t* data,
                                 size_t len,
                                 udp::endpoint* remote_ep) {
  StunMessage msg(local_ufrag_, local_password_, remote_ufrag_);
  if (!msg.Parse(data, len)) {
    // 解析失败可能是由于不匹配（STUN消息不是给这个IceLite的）
    // 在端口复用模式下，这是正常的，应该静默忽略
    spdlog::debug("Stun message parsing failed (likely not for this IceLite) from [ip: {}, port {}]",
                 remote_ep->address().to_string(), remote_ep->port());
    // 不触发OnIceConnectionError，因为可能只是消息不匹配
    return;
  }

  if (msg.HasUseCandidate()) {
    auto result = valid_candidates_.find(*remote_ep);
    if (result != valid_candidates_.end()) {
      old_favored_candidate_ = favored_candidate_;
      favored_candidate_ = *remote_ep;
      if (old_favored_candidate_ != favored_candidate_) {
        spdlog::debug("Ice connect completed. remote: [ip: {}, port {}]",
                      remote_ep->address().to_string(), remote_ep->port());
        if (observer_)
          observer_->OnIceConnectionCompleted();
      }
    }
  }

  valid_candidates_.emplace(*remote_ep);

  msg.SetXorMappedAddress(remote_ep);
  msg.CreateResponse();
  if (observer_)
    observer_->OnStunMessageSend(msg.Data(), msg.Size(), remote_ep);
}

const std::string& IceLite::GetLocalUfrag() const {
  return local_ufrag_;
}

const std::string& IceLite::GetLocalPassword() const {
  return local_password_;
}

const udp::endpoint* IceLite::GetFavoredCandidate() const {
  return &favored_candidate_;
}