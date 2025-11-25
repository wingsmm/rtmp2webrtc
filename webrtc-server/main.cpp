#include <sys/resource.h>

#include <algorithm>
#include <iostream>
#include <vector>

#include <asio.hpp>
#include "dtls_context.h"
#include "hmac_sha1.h"
#include "media_packet_pool.h"
#include "media_source_manager.h"
#include "server_config.h"
#include "signaling_server.h"
#include "spdlog/spdlog.h"
#include "srtp_session.h"
#include "webrtc_transport_manager.h"

// 将字符串转换为日志级别
static spdlog::level::level_enum StringToLogLevel(const std::string& level) {
  std::string lower = level;
  std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
  
  if (lower == "trace") return spdlog::level::trace;
  if (lower == "debug") return spdlog::level::debug;
  if (lower == "info") return spdlog::level::info;
  if (lower == "warn") return spdlog::level::warn;
  if (lower == "error" || lower == "err") return spdlog::level::err;
  if (lower == "critical") return spdlog::level::critical;
  if (lower == "off") return spdlog::level::off;
  return spdlog::level::info;
}

int main(int argc, char* argv[]) {
#ifndef NDEBUG
  rlimit l = {RLIM_INFINITY, RLIM_INFINITY};
  setrlimit(RLIMIT_CORE, &l);
#endif

  std::string config_file = argc > 1 ? argv[1] : "./config.toml";
  if (!ServerConfig::GetInstance().Load(config_file)) {
    std::cerr << "Failed to load config file: " << config_file << std::endl;
    return EXIT_FAILURE;
  }

  spdlog::set_level(StringToLogLevel(ServerConfig::GetInstance().GetLogLevel()));

  // 从配置中读取 MediaPacketPool 最大池大小并设置
  size_t max_pool_size = ServerConfig::GetInstance().GetMediaPacketPoolMaxSize();
  MediaPacketPool::GetInstance().SetMaxPoolSize(max_pool_size);
  spdlog::debug("MediaPacketPool: max pool size set to {} packets", max_pool_size);

  // 启动WebRTC传输管理器 
  WebrtcTransportManager::GetInstance().Start();

  // 初始化DTLS上下文   
  if (!DtlsContext::GetInstance().Initialize()) {
    spdlog::error("Failed to initialize dtls.");
    return EXIT_FAILURE;
  }
  // 初始化libsrtp库 
  if (!LibSrtpInitializer::GetInstance().Initialize()) {
    spdlog::error("Failed to initialize libsrtp.");
    return EXIT_FAILURE;
  }

  // 创建Asio IO上下文和信令服务器实例 
  asio::io_context ioc;
  std::shared_ptr<SignalingServer> server = std::make_shared<SignalingServer>(ioc);

  // 启动信令服务器
  if (!server->Start(ServerConfig::GetInstance().GetIp(), ServerConfig::GetInstance().GetSignalingServerPort())) {
    spdlog::error("Signaling server failed to start.");
    WebrtcTransportManager::GetInstance().Stop();
    return EXIT_FAILURE;
  }
 
  // 处理系统信号（如SIGINT）以便优雅关闭
  asio::signal_set signals(ioc, SIGINT);
  signals.async_wait(
      [&](const asio::error_code& error, int signal_number) {
        if (signal_number == SIGINT && !error) {
          ioc.stop();
          MediaSourceManager::GetInstance().StopAll();
          WebrtcTransportManager::GetInstance().Stop();
        }
      });

  // 运行IO上下文 
  ioc.run();

  return EXIT_SUCCESS;
}