#include <sys/resource.h>

#include <iostream>
#include <vector>

#include "boost/asio.hpp"
#include "dtls_context.h"
#include "hmac_sha1.h"
#include "media_source_manager.h"
#include "server_config.h"
#include "signaling_server.h"
#include "spdlog/spdlog.h"
#include "srtp_session.h"
#include "webrtc_transport_manager.h"

int main(int argc, char* argv[]) {
  // 根据是否定义NDEBUG宏设置日志级别  
#ifdef NDEBUG
  spdlog::set_level(spdlog::level::info);
#else
  rlimit l = {RLIM_INFINITY, RLIM_INFINITY};
  setrlimit(RLIMIT_CORE, &l);
  spdlog::set_level(spdlog::level::debug);
#endif

  // 加载配置文件  
  if (!ServerConfig::GetInstance().Load("../config.toml")) {
    spdlog::error("Failed to load config file.");
    return EXIT_FAILURE;
  }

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

  // 创建Boost Asio IO上下文和信令服务器实例 
  boost::asio::io_context ioc;
  std::shared_ptr<SignalingServer> server = std::make_shared<SignalingServer>(ioc);

  // 启动信令服务器
  if (!server->Start(ServerConfig::GetInstance().GetIp(), ServerConfig::GetInstance().GetSignalingServerPort())) {
    spdlog::error("Signaling server failed to start.");
    WebrtcTransportManager::GetInstance().Stop();
    return EXIT_FAILURE;
  }
 
  // 处理系统信号（如SIGINT）以便优雅关闭
  boost::asio::signal_set signals(ioc, SIGINT);
  signals.async_wait(
      [&](const boost::system::error_code& error, int signal_number) {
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