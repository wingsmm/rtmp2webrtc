#pragma once

#include <cstdint>
#include <string>
#include <string_view>

class ServerConfig {  
 public:  
  // 获取类的单例引用  
  static ServerConfig& GetInstance();  
  
  // 从JSON文件中加载配置  
  bool Load(std::string_view json_file_name);  
  
  // 获取服务器的IP地址  
  const std::string& GetIp() const;  
  
  // 获取对外宣布的IP地址（可能用于NAT穿透等场景）  
  const std::string& GetAnnouncedIp() const;  
  
  // 获取信令服务器的端口号  
  uint16_t GetSignalingServerPort() const;  
  
  // 获取WebRTC使用的最大端口号  
  uint16_t GetWebRtcMaxPort() const;  
  
  // 获取WebRTC使用的最小端口号  
  uint16_t GetWebRtcMinPort() const;  
  
  // 获取WebRTC固定端口（0表示使用范围分配模式）
  uint16_t GetWebRtcPort() const;
  
  // 获取是否启用GOP缓存的标志  
  bool GetEnableGopCache() const;  
  
  // 获取日志级别
  const std::string& GetLogLevel() const;
  
  // 获取日志采样间隔（秒）
  int GetLogSamplingInterval() const;
  
  // 获取 RTMP 连接超时时间（秒）
  int GetRtmpTimeout() const;
  
  // 获取关键帧超时时间（毫秒）
  int GetKeyframeTimeoutMs() const;
  
  // 获取 PLI 冷却时间（毫秒）
  int GetPliCooldownMs() const;
  
  // 获取 GOP 缓存最大大小（包数量）
  size_t GetGopCacheMaxSize() const;
  
  // 获取 MediaPacketPool 最大池大小（包数量）
  size_t GetMediaPacketPoolMaxSize() const;
  
  // 获取是否启用本地文件录制
  bool GetEnableFileRecording() const;
  
  // 获取录制文件保存路径
  const std::string& GetRecordFilePath() const;
  
 private:  
  // 私有构造函数，确保单例模式  
  ServerConfig() = default;  
  
  // 服务器IP地址  
  std::string ip_;  
  
  // 对外宣布的IP地址  
  std::string announced_ip_;  
  
  // 信令服务器端口号  
  uint16_t signaling_server_port_;  
  
  // WebRTC使用的最大端口号  
  uint16_t webrtc_max_port_;  
  
  // WebRTC使用的最小端口号  
  uint16_t webrtc_min_port_;  
  
  // WebRTC固定端口（0表示使用范围分配模式，>0表示使用固定端口模式）
  uint16_t webrtc_port_;
  
  // 是否启用GOP缓存的标志  
  bool enable_gop_cache_;  
  
  // 日志级别
  std::string log_level_;
  
  // 日志采样间隔（秒）
  int log_sampling_interval_seconds_;
  
  // RTMP 连接超时时间（秒）
  int rtmp_timeout_seconds_;
  
  // 关键帧超时时间（毫秒）
  int keyframe_timeout_ms_{2000};
  
  // PLI 冷却时间（毫秒）
  int pli_cooldown_ms_{1000};
  
  // GOP 缓存最大大小（包数量，默认 1000）
  size_t gop_cache_max_size_;
  
  // MediaPacketPool 最大池大小（包数量，默认 100）
  size_t media_packet_pool_max_size_;
  
  // 是否启用本地文件录制（默认 false）
  bool enable_file_recording_;
  
  // 录制文件保存路径（默认 "recordings"）
  std::string record_file_path_;
};