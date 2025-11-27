#include "server_config.h"

#include "toml.hpp"
#include "spdlog/spdlog.h"

ServerConfig& ServerConfig::GetInstance() {
  static ServerConfig server_config;
  return server_config;
}

bool ServerConfig::Load(std::string_view json_file_name) {
  try {
    const auto data = toml::parse(std::string(json_file_name));
    ip_ = toml::find<std::string>(data, "ip");
    announced_ip_ = toml::find<std::string>(data, "announcedIp");
    signaling_server_port_  = toml::find<uint16_t>(data, "signalingServerPort");
    webrtc_min_port_ = toml::find<uint16_t>(data, "webrtcMinPort");
    webrtc_max_port_ = toml::find<uint16_t>(data, "webrtcMaxPort");
    // webrtcPort 为可选字段，如果不存在或为0则使用范围分配模式
    webrtc_port_ = data.contains("webrtcPort") ? toml::find<uint16_t>(data, "webrtcPort") : 0;
    enable_gop_cache_ = toml::find<bool>(data, "enableGopCache");
    log_level_ = data.contains("logLevel") ? toml::find<std::string>(data, "logLevel") : "info";
    // logSamplingInterval 为可选字段，如果不存在则使用默认值 5 秒
    log_sampling_interval_seconds_ = data.contains("logSamplingInterval") 
        ? toml::find<int>(data, "logSamplingInterval") : 5;
    // rtmpTimeout 为可选字段，如果不存在则使用默认值 10 秒
    rtmp_timeout_seconds_ = data.contains("rtmpTimeout") 
        ? toml::find<int>(data, "rtmpTimeout") : 10;
    // gopCacheMaxSize 为可选字段，如果不存在则使用默认值 1000
    gop_cache_max_size_ = data.contains("gopCacheMaxSize") 
      ? toml::find<size_t>(data, "gopCacheMaxSize") : 1000;
    // mediaPacketPoolMaxSize 为可选字段，如果不存在则使用默认值 100
    media_packet_pool_max_size_ = data.contains("mediaPacketPoolMaxSize") 
        ? toml::find<size_t>(data, "mediaPacketPoolMaxSize") : 100;
    // enableFileRecording 为可选字段，如果不存在则使用默认值 false
    enable_file_recording_ = data.contains("enableFileRecording") 
        ? toml::find<bool>(data, "enableFileRecording") : false;
    // recordFilePath 为可选字段，如果不存在则使用默认值 "recordings"
    record_file_path_ = data.contains("recordFilePath") 
        ? toml::find<std::string>(data, "recordFilePath") : "recordings";
    // keyframeTimeoutMs 为可选字段，默认 2000 ms
    keyframe_timeout_ms_ = data.contains("keyframeTimeoutMs")
      ? toml::find<int>(data, "keyframeTimeoutMs") : 2000;
    // pliCooldownMs 为可选字段，默认 1000 ms
    pli_cooldown_ms_ = data.contains("pliCooldownMs")
      ? toml::find<int>(data, "pliCooldownMs") : 1000;
  } catch (...) {
    spdlog::error("Parse config file failed.");
    return false;
  }

  return true;
}

const std::string& ServerConfig::GetIp() const {
  return ip_;
}

const std::string& ServerConfig::GetAnnouncedIp() const {
  return announced_ip_;
}

uint16_t ServerConfig::GetSignalingServerPort() const {
  return signaling_server_port_;
}

uint16_t ServerConfig::GetWebRtcMaxPort() const {
  return webrtc_max_port_;
}

uint16_t ServerConfig::GetWebRtcMinPort() const {
  return webrtc_min_port_;
}

uint16_t ServerConfig::GetWebRtcPort() const {
  return webrtc_port_;
}

bool ServerConfig::GetEnableGopCache() const {
  return enable_gop_cache_;
}

const std::string& ServerConfig::GetLogLevel() const {
  return log_level_;
}

int ServerConfig::GetLogSamplingInterval() const {
  return log_sampling_interval_seconds_;
}

int ServerConfig::GetRtmpTimeout() const {
  return rtmp_timeout_seconds_;
}

int ServerConfig::GetKeyframeTimeoutMs() const {
  return keyframe_timeout_ms_;
}

int ServerConfig::GetPliCooldownMs() const {
  return pli_cooldown_ms_;
}

size_t ServerConfig::GetGopCacheMaxSize() const {
  return gop_cache_max_size_;
}

size_t ServerConfig::GetMediaPacketPoolMaxSize() const {
  return media_packet_pool_max_size_;
}

bool ServerConfig::GetEnableFileRecording() const {
  return enable_file_recording_;
}

const std::string& ServerConfig::GetRecordFilePath() const {
  return record_file_path_;
}
