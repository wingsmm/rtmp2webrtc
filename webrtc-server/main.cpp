#include <sys/resource.h>
#include <unistd.h>
#include <limits.h>
#include <filesystem>
#include <cstring>

#include <algorithm>
#include <iostream>
#include <vector>
#include <memory>

#include <asio.hpp>
#include "dtls_context.h"
#include "hmac_sha1.h"
#include "media_packet_pool.h"
#include "rtmp/rtmp_manager.h"
#include "server_config.h"
#include "signaling_server.h"
#include "spdlog/spdlog.h"
#include "spdlog/sinks/basic_file_sink.h"
#include "spdlog/sinks/stdout_color_sinks.h"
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

  // 【日志配置】设置日志输出到文件和控制台
  // 获取可执行文件路径
  std::filesystem::path exe_dir;
  char exe_path[PATH_MAX];
  ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
  if (len != -1) {
    exe_path[len] = '\0';
    exe_dir = std::filesystem::path(exe_path).parent_path();
  } else {
    // 如果 readlink 失败，尝试使用 argv[0] 并转换为绝对路径
    try {
      std::filesystem::path argv0_path(argv[0]);
      if (argv0_path.is_absolute()) {
        exe_dir = argv0_path.parent_path();
      } else {
        // 相对路径，转换为绝对路径
        exe_dir = std::filesystem::absolute(argv0_path).parent_path();
      }
    } catch (...) {
      // 如果都失败，使用当前工作目录
      exe_dir = std::filesystem::current_path();
    }
  }
  
  std::string log_file = (exe_dir / "rtc_server.log").string();
  
  // 创建文件 sink（truncate 模式，启动时清空文件）
  auto file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(log_file, true);
  file_sink->set_level(spdlog::level::trace);
  
  // 创建控制台 sink（同时输出到终端）
  auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
  console_sink->set_level(spdlog::level::info);  // 控制台只显示 info 及以上级别
  
  // 创建组合 logger（同时输出到文件和控制台）
  std::vector<spdlog::sink_ptr> sinks{file_sink, console_sink};
  auto logger = std::make_shared<spdlog::logger>("multi_sink", sinks.begin(), sinks.end());
  logger->set_level(StringToLogLevel(ServerConfig::GetInstance().GetLogLevel()));
  logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
  logger->flush_on(spdlog::level::info);  // info 及以上级别立即刷新（确保日志及时写入文件）
  
  // 设置为默认 logger
  spdlog::set_default_logger(logger);
  
  // 启动时立即刷新，确保日志文件创建成功
  logger->flush();
  
  spdlog::info("Log file: {} (truncated on startup)", log_file);
  logger->flush();  // 确保启动日志立即写入文件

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
          RtmpManager::GetInstance().StopAllPullers();
          RtmpManager::GetInstance().StopAllPushers();
          WebrtcTransportManager::GetInstance().Stop();
        }
      });

  // 运行IO上下文 
  ioc.run();

  return EXIT_SUCCESS;
}