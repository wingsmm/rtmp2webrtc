#pragma once

#include <cstdint>
#include <optional>
#include <memory>
#include <string>
#include <unordered_map>

#include "rtmp_pusher.h"
#include "rtmp_puller.h"
#include "nlohmann/json.hpp"
#include "core/random.h"

/**
 * @brief 统一管理所有 RTMP 推流和拉流会话
 */
class RtmpManager {
 public:
  static RtmpManager& GetInstance();

  // ========== 推流管理 ==========
  /**
   * @brief 添加并启动 RTMP 推流
   * @param url RTMP 推流地址
   * @return 推流会话 ID
   */
  std::optional<std::string> AddPusher(const std::string& url);

  /**
   * @brief 移除并停止 RTMP 推流
   * @param id 推流会话 ID
   */
  void RemovePusher(const std::string& id);

  /**
   * @brief 查询推流器
   * @param id 推流会话 ID
   * @return 推流器指针，如果不存在返回 nullptr
   */
  std::shared_ptr<RtmpPusher> QueryPusher(const std::string& id);

  /**
   * @brief 列出所有推流会话
   * @return JSON 数组，描述所有推流会话
   */
  nlohmann::json ListPushers();

  /**
   * @brief 停止所有推流会话
   */
  void StopAllPushers();

  /**
   * @brief 获取活跃推流数量
   * @return 活跃推流数量
   */
  size_t GetActivePusherCount() const;

  // ========== 拉流管理 ==========
  /**
   * @brief 添加并启动 RTMP 拉流
   * @param url RTMP 拉流地址
   * @return 拉流会话 ID
   */
  std::optional<std::string> AddPuller(const std::string& url);

  /**
   * @brief 移除并停止 RTMP 拉流
   * @param id 拉流会话 ID
   */
  void RemovePuller(const std::string& id);

  /**
   * @brief 查询拉流器
   * @param id 拉流会话 ID
   * @return 拉流器指针，如果不存在返回 nullptr
   */
  std::shared_ptr<RtmpPuller> QueryPuller(const std::string& id);

  /**
   * @brief 列出所有拉流会话
   * @return JSON 数组，描述所有拉流会话
   */
  nlohmann::json ListPullers();

  /**
   * @brief 停止所有拉流会话
   */
  void StopAllPullers();

  /**
   * @brief 获取活跃拉流数量
   * @return 活跃拉流数量
   */
  size_t GetActivePullerCount() const;

  /**
   * @brief 获取所有拉流的总包数
   * @return 总包数（视频 + 音频）
   */
  uint64_t GetTotalPacketCount() const;

 private:
  RtmpManager() = default;
  std::unordered_map<std::string, std::shared_ptr<RtmpPusher>> pushers_;
  std::unordered_map<std::string, std::shared_ptr<RtmpPuller>> pullers_;
  Random random_;
};

