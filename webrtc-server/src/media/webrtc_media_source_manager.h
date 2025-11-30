#pragma once

#include <cstdint>
#include <optional>
#include <memory>
#include <string>
#include <unordered_map>

#include "webrtc_media_source.h"
#include "nlohmann/json.hpp"
#include "core/random.h"

/**
 * @brief 统一管理所有 WebRTC 媒体源（webrtc2webrtc 透传转发）
 */
class WebrtcMediaSourceManager {
 public:
  static WebrtcMediaSourceManager& GetInstance();

  /**
   * @brief 添加媒体源
   * @param stream_id 流 ID（如果为空，自动生成）
   * @return 流 ID
   */
  std::string AddSource(const std::string& stream_id = "");

  /**
   * @brief 移除媒体源
   * @param stream_id 流 ID
   */
  void RemoveSource(const std::string& stream_id);

  /**
   * @brief 查询媒体源
   * @param stream_id 流 ID
   * @return 媒体源指针，如果不存在返回 nullptr
   */
  std::shared_ptr<WebrtcMediaSource> QuerySource(const std::string& stream_id);

  /**
   * @brief 列出所有媒体源
   * @return JSON 数组，描述所有媒体源
   */
  nlohmann::json ListSources();

  /**
   * @brief 停止所有媒体源
   */
  void StopAllSources();

  /**
   * @brief 获取活跃媒体源数量
   * @return 活跃媒体源数量
   */
  size_t GetActiveSourceCount() const;

  /**
   * @brief 获取所有媒体源的总包数
   * @return 总包数（视频 + 音频）
   */
  uint64_t GetTotalPacketCount() const;

 private:
  WebrtcMediaSourceManager() = default;
  std::unordered_map<std::string, std::shared_ptr<WebrtcMediaSource>> sources_;
  Random random_;
};

