# rtmp2webrtc

一个将 RTMP 流转换为 WebRTC 流的流媒体服务器项目。

## 项目概述

该项目允许接收 RTMP（Real-Time Messaging Protocol）流，并通过 WebRTC（Web Real-Time Communication）协议在浏览器中低延迟播放。适用于直播、视频会议等场景。

## 项目结构

- `webrtc-client/`：WebRTC 客户端（HTML/JavaScript），用于在浏览器中播放流。
- `rtmp-server/`：RTMP 服务器（Node.js），基于 Node Media Server，用于接收和处理 RTMP 流。
- `webrtc-server/`：WebRTC 服务器（C++），核心服务器，处理 WebRTC 传输和媒体转换。

## 安装和运行

### 依赖
- Ubuntu 18.04 或兼容系统。
- Node.js（用于 rtmp-server 和 webrtc-client）。
- C++ 编译器、CMake（用于 webrtc-server）。
- 第三方库：Boost、OpenSSL、FFmpeg、Opus 等（通过 `webrtc-server/install.sh` 安装）。

### 步骤
1. **克隆项目**：
   ```bash
   git clone <repository-url>
   cd rtmp2webrtc
   ```

2. **安装依赖**：
   - 对于 webrtc-server：运行 `cd webrtc-server && ./install.sh`。

3. **构建 webrtc-server**：
   ```bash
   cd webrtc-server
   mkdir build && cd build
   cmake ..
   make
   ```

4. **配置**：
   - 编辑 `webrtc-server/config.toml` 配置服务器参数。

5. **运行**：
   - 启动 RTMP 服务器：`cd rtmp-server && npm install && npm start`。
   - 启动 WebRTC 服务器：`cd webrtc-server/build && ./WebrtcStreamServer`。
   - 打开客户端：浏览器访问 `webrtc-client/public/index.html`。

## API

WebRTC 服务器提供 REST API 管理流：
- `POST /streams`：添加流。
- `DELETE /streams/{id}`：删除流。
- `GET /streams`：列出流。

详情见 `webrtc-server/README.md`。

## 许可证

[添加许可证信息，如果适用]

## 贡献

欢迎提交 Issue 和 Pull Request。