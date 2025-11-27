#pragma once

#include <cstdint>
#include <optional>
#include <memory>
#include <string>
#include <unordered_map>

#include "file_recorder.h"

/**
 * @brief 管理所有文件录制会话
 */
class FileRecorderManager {
 public:
  static FileRecorderManager& GetInstance();

  /**
   * @brief 开始录制
   * @param pusher_id 推流会话 ID
   * @param rtmp_url RTMP URL（用于提取 app 和 stream 信息）
   * @param record_path 录制文件保存路径（目录或文件）
   * @return 是否成功
   */
  bool StartRecording(const std::string& pusher_id, const std::string& rtmp_url, const std::string& record_path);

  /**
   * @brief 停止录制
   * @param pusher_id 推流会话 ID
   * @return 是否成功
   */
  bool StopRecording(const std::string& pusher_id);

  /**
   * @brief 查询录制器
   * @param pusher_id 推流会话 ID
   * @return 录制器指针，如果不存在返回 nullptr
   */
  std::shared_ptr<FileRecorder> Query(const std::string& pusher_id);

  /**
   * @brief 检查是否正在录制
   * @param pusher_id 推流会话 ID
   * @return 是否正在录制
   */
  bool IsRecording(const std::string& pusher_id) const;

  /**
   * @brief 移除录制器（停止并清理）
   * @param pusher_id 推流会话 ID
   */
  void Remove(const std::string& pusher_id);

  /**
   * @brief 设置 CompositeObserver（用于动态更新 recorder）
   * @param pusher_id 推流会话 ID
   * @param observer CompositeObserver 的 shared_ptr（确保生命周期）
   */
  void SetCompositeObserver(const std::string& pusher_id, std::shared_ptr<void> observer);

  /**
   * @brief 获取 CompositeObserver
   * @param pusher_id 推流会话 ID
   * @return CompositeObserver 的 shared_ptr
   */
  std::shared_ptr<void> GetCompositeObserver(const std::string& pusher_id) const;

 private:
  FileRecorderManager() = default;
  std::unordered_map<std::string, std::shared_ptr<FileRecorder>> database_;
  // 保存 CompositeObserver 的 shared_ptr，确保生命周期与 WebrtcTransport 一致
  // 使用 void* 避免循环依赖，实际类型是 CompositeObserver
  std::unordered_map<std::string, std::shared_ptr<void>> composite_observers_;
};

