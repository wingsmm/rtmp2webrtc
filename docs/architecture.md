# 项目架构文档

## 1. 项目概述

rtmp2webrtc 是一个将 RTMP 流转换为 WebRTC 流的流媒体服务器项目。它接收来自 RTMP 服务器的实时音视频流，并通过 WebRTC 协议在浏览器中低延迟播放，适用于直播、视频会议等场景。

## 2. 整体架构

```
┌─────────────┐
│  RTMP推流端 │ (OBS, FFmpeg等)
└──────┬──────┘
       │ RTMP协议
       ▼
┌─────────────┐
│ RTMP Server │ (Node.js, Node Media Server)
└──────┬──────┘
       │ RTMP拉流
       ▼
┌─────────────────────────────────────┐
│      WebRTC Server (C++)            │
│  ┌───────────────────────────────┐  │
│  │   Signaling Server (HTTP)     │  │
│  │   - 流管理API                  │  │
│  │   - WebRTC信令交换             │  │
│  └───────────────┬───────────────┘  │
│                  │                   │
│  ┌───────────────▼───────────────┐  │
│  │   MediaSourceManager          │  │
│  │   - 管理多个MediaSource        │  │
│  │   - 流的生命周期管理           │  │
│  └───────────────┬───────────────┘  │
│                  │                   │
│  ┌───────────────▼───────────────┐  │
│  │   MediaSource                 │  │
│  │   - 从RTMP拉流                │  │
│  │   - H264视频解码              │  │
│  │   - 音频转码(Opus)            │  │
│  │   - 观察者模式分发数据包       │  │
│  └───────────────┬───────────────┘  │
│                  │                   │
│  ┌───────────────▼───────────────┐  │
│  │   WebrtcTransportManager      │  │
│  │   - 管理WebRTC传输连接          │  │
│  └───────────────┬───────────────┘  │
│                  │                   │
│  ┌───────────────▼───────────────┐  │
│  │   WebrtcTransport             │  │
│  │   - ICE连接建立               │  │
│  │   - DTLS握手                  │  │
│  │   - SRTP加密传输               │  │
│  │   - RTP/RTCP包处理             │  │
│  └───────────────────────────────┘  │
└─────────────────────────────────────┘
       │ WebRTC协议 (UDP)
       ▼
┌─────────────┐
│ Web Browser │ (Chrome, Edge等)
│ (WebRTC客户端)│
└─────────────┘
```

## 3. 核心模块说明

### 3.1 信令层 (Signaling)

**位置**: `webrtc-server/src/signaling/`

**主要组件**:
- `SignalingServer`: HTTP服务器，处理信令请求
- `SignalingSession`: 处理单个HTTP会话

**功能**:
- 流管理API (`POST /streams`, `GET /streams`, `DELETE /streams/{id}`)
- WebRTC信令交换 (`POST /play`)
- SDP Offer/Answer交换

### 3.2 媒体源层 (Media Source)

**位置**: `webrtc-server/src/media/`

**主要组件**:

#### MediaSource
- **功能**: 
  - 从RTMP URL拉取流
  - 使用FFmpeg解码H264视频
  - 音频转码为Opus格式
  - 观察者模式分发媒体包
  - 支持GOP缓存（用于新客户端快速起播）
  - 无观察者时自动停止拉流，节省资源

- **关键特性**:
  - 多观察者支持（一个流可被多个客户端观看）
  - 自动重连机制（客户端断开后重新连接可恢复拉流）
  - 线程安全的状态管理

#### MediaSourceManager
- **功能**: 管理多个MediaSource实例
- **职责**: 流的创建、查询、删除

#### OpusTranscoder
- **功能**: 将输入音频格式转码为Opus格式（WebRTC标准音频编码）

#### GopCache
- **功能**: 缓存GOP（Group of Pictures），新客户端连接时快速发送缓存数据

### 3.3 传输层 (Transport)

**位置**: `webrtc-server/src/transport/`

**主要组件**:

#### WebrtcTransport
- **功能**: WebRTC传输的核心类
- **职责**:
  - ICE连接建立（ICE Lite实现）
  - DTLS握手和证书管理
  - SRTP加密/解密
  - RTP/RTCP包封装和发送
  - 媒体流管理

#### WebrtcTransportManager
- **功能**: 管理所有WebrtcTransport实例
- **职责**: 连接的创建、维护、清理

#### UdpSocket
- **功能**: UDP套接字封装，处理UDP数据收发

### 3.4 协议层

#### ICE (Interactive Connectivity Establishment)
**位置**: `webrtc-server/src/ice/`
- **功能**: NAT穿透，建立P2P连接
- **实现**: ICE Lite（服务器端简化实现）

#### DTLS (Datagram Transport Layer Security)
**位置**: `webrtc-server/src/dtls/`
- **功能**: 安全传输层，用于密钥交换
- **职责**: DTLS握手、证书管理

#### SRTP (Secure Real-time Transport Protocol)
**位置**: `webrtc-server/src/srtp/`
- **功能**: 加密RTP/RTCP数据包
- **职责**: 媒体数据加密/解密

#### RTP/RTCP
**位置**: `webrtc-server/src/rtp/`
- **功能**: 实时传输协议
- **职责**: RTP包封装、RTCP反馈处理（NACK等）

### 3.5 客户端 (Client)

**位置**: `webrtc-client/`

**主要组件**:
- `index.html`: 用户界面
- `client.js`: WebRTC客户端实现
  - RTCPeerConnection管理
  - SDP交换
  - 媒体流接收和播放

## 4. 数据流

### 4.1 流添加流程

```
1. 客户端 → POST /streams {url: "rtmp://..."}
2. SignalingServer → MediaSourceManager::Add()
3. MediaSourceManager → 创建MediaSource
4. MediaSource → Open(url) → 连接RTMP服务器
5. MediaSource → Start() → 启动拉流线程
6. 返回 streamId 给客户端
```

### 4.2 WebRTC连接建立流程

```
1. 客户端 → POST /play {streamId, offer}
2. SignalingServer → 查找MediaSource
3. SignalingServer → 创建WebrtcTransport
4. WebrtcTransport → SetOffer(offer)
5. WebrtcTransport → Start() → 启动UDP监听
6. WebrtcTransport → CreateAnswer() → 生成SDP Answer
7. MediaSource → RegisterObserver(WebrtcTransport)
8. 返回 answer 给客户端
9. 客户端 ↔ WebrtcTransport: ICE候选交换
10. 客户端 ↔ WebrtcTransport: DTLS握手
11. 连接建立，开始传输媒体数据
```

### 4.3 媒体数据传输流程

```
1. MediaSource::ReadPacket() 线程
   ↓
2. FFmpeg读取RTMP流 → H264视频包 + 原始音频包
   ↓
3. 视频: H264 → BSF处理 → MediaPacket
   音频: 原始音频 → OpusTranscoder → Opus → MediaPacket
   ↓
4. MediaSource → OnMediaPacketGenerated() → 通知所有Observer
   ↓
5. WebrtcTransport → OnMediaPacketGenerated()
   ↓
6. MediaStream → ReceiveH264Packet() / ReceiveOpusPacket()
   ↓
7. StreamTrack → 封装为RTP包
   ↓
8. SRTP加密
   ↓
9. UDP发送 → 客户端
```

### 4.4 客户端断开流程

```
1. 客户端关闭连接 → DTLS close_notify
2. WebrtcTransport → OnDtlsTransportShutdown()
3. WebrtcTransport → Shutdown()
4. WebrtcTransport → ~WebrtcTransport()
5. MediaSource → DeregisterObserver()
6. MediaSource → 检查observers是否为空
7. 如果为空 → Stop() → 停止拉流，释放资源
```

## 5. 技术栈

### 5.1 后端 (C++)

- **网络库**: Asio (独立版本，不依赖Boost)
- **媒体处理**: FFmpeg (libavformat, libavcodec, libavutil)
- **音频编码**: Opus
- **加密**: OpenSSL (DTLS), libsrtp (SRTP)
- **配置**: TOML (cpptoml)
- **日志**: spdlog
- **构建**: CMake

### 5.2 前端

- **语言**: JavaScript (ES6+)
- **WebRTC API**: RTCPeerConnection
- **HTTP客户端**: XMLHttpRequest
- **服务器**: Node.js (Express)

### 5.3 RTMP服务器

- **技术**: Node.js
- **框架**: Node Media Server

## 6. 关键设计模式

### 6.1 观察者模式 (Observer Pattern)

- `MediaSource` 使用观察者模式向多个 `WebrtcTransport` 分发媒体包
- 支持动态添加/移除观察者
- 实现了一对多的数据分发

### 6.2 单例模式 (Singleton Pattern)

- `MediaSourceManager`: 全局唯一的流管理器
- `WebrtcTransportManager`: 全局唯一的传输管理器
- `ServerConfig`: 全局配置管理
- `DtlsContext`: DTLS上下文管理

### 6.3 工厂模式 (Factory Pattern)

- `MediaSourceManager::Add()`: 创建MediaSource实例
- `SignalingServer`: 创建WebrtcTransport实例

### 6.4 策略模式 (Strategy Pattern)

- 不同的媒体编码策略（H264, Opus）
- 不同的传输协议（UDP, DTLS, SRTP）

## 7. 线程模型

### 7.1 主线程
- 运行Asio IO Context
- 处理HTTP请求和信令
- 事件循环

### 7.2 MediaSource工作线程
- 每个MediaSource一个独立线程
- 执行 `ReadPacket()` 循环
- 从RTMP拉流并处理

### 7.3 WebrtcTransport工作线程
- 每个WebrtcTransport一个独立线程
- 运行Asio IO Context
- 处理UDP数据收发、DTLS、SRTP

### 7.4 线程安全
- 使用 `std::mutex` 保护共享资源
- 使用 `std::atomic` 保护标志位
- 观察者列表使用互斥锁保护

## 8. 资源管理

### 8.1 流生命周期
- 添加流: 创建MediaSource，开始拉流
- 无观察者: 自动停止拉流，释放资源
- 新观察者: 自动恢复拉流
- 删除流: 停止并释放所有资源

### 8.2 内存管理
- 使用智能指针 (`std::shared_ptr`, `std::unique_ptr`)
- RAII原则管理资源
- 防止内存泄漏和重复释放

### 8.3 连接管理
- WebrtcTransport使用 `shared_from_this` 管理生命周期
- 客户端断开时自动清理资源
- 防止资源泄漏

## 9. 配置说明

配置文件: `webrtc-server/config.toml`

主要配置项:
- `ip`: 服务器IP地址
- `signalingServerPort`: 信令服务器端口
- `webrtcMinPort` / `webrtcMaxPort`: WebRTC UDP端口范围
- `enableGopCache`: 是否启用GOP缓存

## 10. 性能优化

### 10.1 已实现的优化
- 无观察者时自动停止拉流，节省CPU和网络资源
- GOP缓存支持新客户端快速起播
- 日志打印频率控制，减少I/O开销
- 线程池和异步I/O提高并发性能

### 10.2 可优化点
- 多路复用同一流的多个客户端
- 视频编码参数优化
- 网络拥塞控制
- 缓冲区大小调优

## 11. 扩展性

### 11.1 水平扩展
- 可以部署多个WebRTC服务器实例
- 使用负载均衡器分发请求
- 每个实例独立管理流

### 11.2 功能扩展
- 支持更多视频编码格式（VP8, VP9等）
- 支持录制功能
- 支持转码和转封装
- 支持多路流混合

## 12. 故障处理

### 12.1 网络故障
- RTMP连接超时检测（10秒）
- 自动重连机制
- 错误日志记录

### 12.2 客户端断开
- 优雅关闭连接
- 自动清理资源
- 支持快速重连

### 12.3 服务器异常
- 信号处理（SIGINT）优雅关闭
- 资源自动释放
- 错误恢复机制

