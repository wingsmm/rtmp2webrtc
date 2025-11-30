#include "webrtc_media_source_manager.h"

#include <algorithm>
#include "spdlog/spdlog.h"

WebrtcMediaSourceManager& WebrtcMediaSourceManager::GetInstance() {
  static WebrtcMediaSourceManager manager;
  return manager;
}

std::string WebrtcMediaSourceManager::AddSource(const std::string& stream_id) {
  std::string id = stream_id.empty() ? random_.RandomString(32) : stream_id;
  
  // 检查是否已存在
  if (sources_.find(id) != sources_.end()) {
    spdlog::warn("WebrtcMediaSourceManager: Source {} already exists", id);
    return id;
  }

  auto source = std::make_shared<WebrtcMediaSource>(id);
  sources_[id] = source;
  spdlog::info("WebrtcMediaSourceManager: Source added, streamId: {}", id);
  return id;
}

void WebrtcMediaSourceManager::RemoveSource(const std::string& stream_id) {
  auto it = sources_.find(stream_id);
  if (it != sources_.end()) {
    sources_.erase(it);
    spdlog::info("WebrtcMediaSourceManager: Source removed, streamId: {}", stream_id);
  } else {
    spdlog::warn("WebrtcMediaSourceManager: Source not found, streamId: {}", stream_id);
  }
}

std::shared_ptr<WebrtcMediaSource> WebrtcMediaSourceManager::QuerySource(const std::string& stream_id) {
  auto it = sources_.find(stream_id);
  return (it == sources_.end()) ? nullptr : it->second;
}

nlohmann::json WebrtcMediaSourceManager::ListSources() {
  nlohmann::json json = nlohmann::json::array();
  for (const auto& [id, source] : sources_) {
    nlohmann::json source_item;
    source_item["id"] = id;
    source_item["hasPublisher"] = source->HasPublisher();
    source_item["videoPacketCount"] = source->GetVideoPacketCount();
    source_item["audioPacketCount"] = source->GetAudioPacketCount();
    source_item["totalPacketCount"] = source->GetTotalPacketCount();
    json.push_back(source_item);
  }
  return json;
}

void WebrtcMediaSourceManager::StopAllSources() {
  for (auto& [id, source] : sources_) {
    source->OnMediaSourceEnd();
  }
  sources_.clear();
}

size_t WebrtcMediaSourceManager::GetActiveSourceCount() const {
  return sources_.size();
}

uint64_t WebrtcMediaSourceManager::GetTotalPacketCount() const {
  uint64_t total = 0;
  for (const auto& [id, source] : sources_) {
    total += source->GetTotalPacketCount();
  }
  return total;
}

