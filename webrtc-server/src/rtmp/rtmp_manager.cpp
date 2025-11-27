#include "rtmp_manager.h"

#include <algorithm>

RtmpManager& RtmpManager::GetInstance() {
  static RtmpManager manager;
  return manager;
}

// ========== 推流管理 ==========
std::optional<std::string> RtmpManager::AddPusher(const std::string& url) {
  auto result = std::find_if(
      pushers_.begin(), pushers_.end(),
      [&url](std::pair<std::string, std::shared_ptr<RtmpPusher>> e) {
        return e.second->Url() == url;
      });
  if (result != pushers_.end())
    return result->first;

  auto pusher = std::make_shared<RtmpPusher>();
  if (!pusher->Open(url))
    return std::nullopt;
  pusher->Start();

  std::string id = random_.RandomString(32);
  pushers_[id] = pusher;
  return id;
}

void RtmpManager::RemovePusher(const std::string& id) {
  auto result = pushers_.find(id);
  if (result != pushers_.end()) {
    (*result).second->Stop();
    pushers_.erase(result);
  }
}

std::shared_ptr<RtmpPusher> RtmpManager::QueryPusher(const std::string& id) {
  auto result = pushers_.find(id);
  return (result == pushers_.end()) ? nullptr : (*result).second;
}

nlohmann::json RtmpManager::ListPushers() {
  nlohmann::json json = nlohmann::json::array();
  for (auto& i : pushers_) {
    nlohmann::json pusherItem;
    pusherItem["id"] = i.first;
    pusherItem["url"] = i.second->Url();
    pusherItem["pushing"] = i.second->IsPushing();
    json.push_back(pusherItem);
  }
  return json;
}

void RtmpManager::StopAllPushers() {
  for (auto& i : pushers_) {
    i.second->Stop();
  }
}

size_t RtmpManager::GetActivePusherCount() const {
  return pushers_.size();
}

// ========== 拉流管理 ==========
std::optional<std::string> RtmpManager::AddPuller(const std::string& url) {
  auto result = std::find_if(
      pullers_.begin(), pullers_.end(),
      [&url](std::pair<std::string, std::shared_ptr<RtmpPuller>> e) {
        return e.second->Url() == url;
      });
  if (result != pullers_.end())
    return result->first;

  auto puller = std::make_shared<RtmpPuller>();
  if (!puller->Open(url))
    return std::nullopt;
  puller->Start();

  std::string id = random_.RandomString(32);
  pullers_[id] = puller;
  return id;
}

void RtmpManager::RemovePuller(const std::string& id) {
  auto result = pullers_.find(id);
  if (result != pullers_.end()) {
    (*result).second->Stop();
    pullers_.erase(result);
  }
}

std::shared_ptr<RtmpPuller> RtmpManager::QueryPuller(const std::string& id) {
  auto result = pullers_.find(id);
  return (result == pullers_.end()) ? nullptr : (*result).second;
}

nlohmann::json RtmpManager::ListPullers() {
  nlohmann::json json = nlohmann::json::array();
  for (auto& i : pullers_) {
    nlohmann::json streamItem;
    streamItem["id"] = i.first;
    streamItem["url"] = i.second->Url();
    json.push_back(streamItem);
  }
  return json;
}

void RtmpManager::StopAllPullers() {
  for (auto& i : pullers_) {
    i.second->Stop();
  }
}

size_t RtmpManager::GetActivePullerCount() const {
  return pullers_.size();
}

uint64_t RtmpManager::GetTotalPacketCount() const {
  uint64_t total = 0;
  for (const auto& pair : pullers_) {
    total += pair.second->GetTotalPacketCount();
  }
  return total;
}

