#include "file_recorder_manager.h"

#include <ctime>
#include <iomanip>
#include <sstream>
#include <filesystem>
#include "spdlog/spdlog.h"

FileRecorderManager& FileRecorderManager::GetInstance() {
  static FileRecorderManager instance;
  return instance;
}

bool FileRecorderManager::StartRecording(const std::string& pusher_id, const std::string& rtmp_url, const std::string& record_path) {
  // 检查是否已经在录制
  if (database_.find(pusher_id) != database_.end() && database_[pusher_id]->IsRecording()) {
    spdlog::warn("FileRecorderManager: Already recording for pusher_id: {}", pusher_id);
    return false;
  }

  // 如果已有录制器但未在录制，先停止
  if (database_.find(pusher_id) != database_.end()) {
    database_[pusher_id]->Stop();
    database_.erase(pusher_id);
  }

  // 创建新的录制器
  auto recorder = std::make_shared<FileRecorder>();
  
  // 处理路径：如果是相对路径，转换为绝对路径（基于当前工作目录）
  std::string final_path = record_path;
  if (!final_path.empty() && !std::filesystem::path(final_path).is_absolute()) {
    // 相对路径，转换为绝对路径
    std::filesystem::path abs_path = std::filesystem::absolute(final_path);
    final_path = abs_path.string();
    spdlog::info("FileRecorderManager: Converted relative path '{}' to absolute path '{}'", record_path, final_path);
  }
  
  // 从 RTMP URL 提取 app 和 stream 信息用于文件名
  // 格式：rtmp://server:port/app/stream
  if (rtmp_url.find("rtmp://") == 0) {
    size_t app_start = rtmp_url.find('/', 7);  // 跳过 "rtmp://"
    if (app_start != std::string::npos) {
      size_t app_end = rtmp_url.find('/', app_start + 1);
      if (app_end != std::string::npos) {
        std::string app = rtmp_url.substr(app_start + 1, app_end - app_start - 1);
        std::string stream = rtmp_url.substr(app_end + 1);
        // 清理 stream 中的特殊字符
        std::string clean_stream = stream;
        for (char& c : clean_stream) {
          if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            c = '_';
          }
        }
        // 如果 record_path 是目录或空，生成文件名
        if (final_path.empty() || final_path.back() == '/' || final_path.back() == '\\') {
          auto now = std::time(nullptr);
          auto tm = *std::localtime(&now);
          char timestamp[32];
          std::strftime(timestamp, sizeof(timestamp), "%Y%m%d_%H%M%S", &tm);
          std::string generated_filename = app + "_" + clean_stream + "_" + timestamp + ".h264";
          
          if (final_path.empty()) {
            // record_path 为空，使用当前工作目录
            final_path = std::filesystem::current_path().string() + "/" + generated_filename;
          } else {
            // record_path 是目录，拼接文件名
            final_path = final_path + generated_filename;
          }
          
          // 确保生成的路径是绝对路径
          if (!std::filesystem::path(final_path).is_absolute()) {
            std::filesystem::path abs_path = std::filesystem::absolute(final_path);
            final_path = abs_path.string();
          }
          
          spdlog::info("FileRecorderManager: Generated filename: {}", final_path);
        }
      }
    }
  }
  
  // 最终检查：确保路径是绝对路径
  if (!final_path.empty() && !std::filesystem::path(final_path).is_absolute()) {
    std::filesystem::path abs_path = std::filesystem::absolute(final_path);
    final_path = abs_path.string();
    spdlog::info("FileRecorderManager: Final converted to absolute path: {}", final_path);
  }

  if (!recorder->Open(final_path)) {
    spdlog::error("FileRecorderManager: Failed to open recording file: {}", final_path);
    return false;
  }

  recorder->Start();
  database_[pusher_id] = recorder;
  
  // 更新 CompositeObserver 的 recorder
  auto it = composite_observers_.find(pusher_id);
  if (it != composite_observers_.end()) {
    // 使用前向声明，通过函数指针调用 SetRecorder
    // 这里需要知道 CompositeObserver 的定义，暂时通过 signaling_session 中的类来调用
    // 为了简化，我们在 signaling_session 的 API 中处理这个逻辑
  }
  
  spdlog::info("FileRecorderManager: Started recording for pusher_id: {}, file: {}", pusher_id, recorder->FilePath());
  return true;
}

bool FileRecorderManager::StopRecording(const std::string& pusher_id) {
  auto it = database_.find(pusher_id);
  if (it == database_.end() || !it->second) {
    spdlog::warn("FileRecorderManager: No recorder found for pusher_id: {}", pusher_id);
    return false;
  }

  it->second->Stop();
  spdlog::info("FileRecorderManager: Stopped recording for pusher_id: {}", pusher_id);
  return true;
}

std::shared_ptr<FileRecorder> FileRecorderManager::Query(const std::string& pusher_id) {
  auto it = database_.find(pusher_id);
  if (it != database_.end()) {
    return it->second;
  }
  return nullptr;
}

bool FileRecorderManager::IsRecording(const std::string& pusher_id) const {
  auto it = database_.find(pusher_id);
  if (it != database_.end() && it->second) {
    return it->second->IsRecording();
  }
  return false;
}

void FileRecorderManager::Remove(const std::string& pusher_id) {
  auto it = database_.find(pusher_id);
  if (it != database_.end()) {
    if (it->second && it->second->IsRecording()) {
      it->second->Stop();
    }
    database_.erase(it);
    spdlog::info("FileRecorderManager: Removed recorder for pusher_id: {}", pusher_id);
  }
  composite_observers_.erase(pusher_id);
}

void FileRecorderManager::SetCompositeObserver(const std::string& pusher_id, std::shared_ptr<void> observer) {
  composite_observers_[pusher_id] = observer;
}

std::shared_ptr<void> FileRecorderManager::GetCompositeObserver(const std::string& pusher_id) const {
  auto it = composite_observers_.find(pusher_id);
  if (it != composite_observers_.end()) {
    return it->second;
  }
  return nullptr;
}

