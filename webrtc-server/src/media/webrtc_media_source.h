#pragma once

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <cstdint>

#include "media/media_packet.h"

class WebrtcTransport;

/**
 * @brief WebRTC 媒体源：管理 WebRTC 推流端，将媒体包转发给拉流端
 * 
 * 类似于 RtmpPuller，但管理的是 WebRTC 推流端而不是 RTMP 流
 */
class WebrtcMediaSource {
 public:
  class Observer {
   public:
    virtual void OnMediaPacketGenerated(MediaPacket::Pointer packet) = 0;
    virtual void OnMediaSourceEnd() = 0;
  };

  // webrtc2webrtc 中继模式：直接转发 RTP 包的观察者接口
  class RtpObserver {
   public:
    // 接收原始 RTP 包（已 SRTP 解密，未加密）
    // data: RTP 包数据
    // size: RTP 包大小
    virtual void OnRtpPacket(const uint8_t* data, size_t size) = 0;
    virtual void OnMediaSourceEnd() = 0;
  };

  explicit WebrtcMediaSource(const std::string& stream_id);
  ~WebrtcMediaSource();

  /**
   * @brief 设置推流端的 WebrtcTransport
   */
  void SetPublisher(std::shared_ptr<WebrtcTransport> publisher);

  /**
   * @brief 注册观察者（拉流端，用于接收 MediaPacket）
   */
  void RegisterObserver(Observer* observer);

  /**
   * @brief 注销观察者
   */
  void DeregisterObserver(Observer* observer);

  /**
   * @brief 注册 RTP 观察者（拉流端，用于直接接收 RTP 包，webrtc2webrtc 中继模式）
   */
  void RegisterRtpObserver(RtpObserver* observer);

  /**
   * @brief 注销 RTP 观察者
   */
  void DeregisterRtpObserver(RtpObserver* observer);

  /**
   * @brief 检查新注册的观察者（webrtc2webrtc 中继模式不使用 GOP 缓存，此方法为空实现）
   */
  void CheckNewObserver();

  /**
   * @brief 获取流 ID
   */
  const std::string& StreamId() const { return stream_id_; }

  /**
   * @brief 检查是否有推流端
   */
  bool HasPublisher() const;

  /**
   * @brief 获取视频包数量
   */
  uint64_t GetVideoPacketCount() const { return video_packet_count_.load(); }

  /**
   * @brief 获取音频包数量
   */
  uint64_t GetAudioPacketCount() const { return audio_packet_count_.load(); }

  /**
   * @brief 获取总包数量
   */
  uint64_t GetTotalPacketCount() const {
    return video_packet_count_.load() + audio_packet_count_.load();
  }

  /**
   * @brief 获取观察者数量（线程安全）
   */
  size_t GetObserverCount() const;

  /**
   * @brief 获取 RTP 观察者数量（线程安全）
   */
  size_t GetRtpObserverCount() const;

  /**
   * @brief 获取推流端的视频 SSRC（用于 webrtc2webrtc 中继模式同步 SSRC）
   * @return 推流端的视频 SSRC，如果未收到 RTP 包则返回 0
   */
  uint32_t GetPublisherVideoSsrc() const;

  /**
   * @brief 等待在指定超时时间内获取推流端的视频 SSRC
   * @param timeout_ms 超时时间（毫秒），0 表示不等待
   * @return 推流端的视频 SSRC，如果超时仍未获取则返回 0
   */
  uint32_t WaitForPublisherVideoSsrc(uint32_t timeout_ms) const;

  /**
   * @brief 请求推流端发送关键帧（通过 RTCP PLI）
   * @param reason 请求原因，用于日志
   * @return 是否成功触发请求
   */
  bool RequestKeyFrameFromPublisher(const std::string& reason);

  /**
   * @brief 更新推流端视频 SSRC（在收到首个 RTP 包时调用）
   */
  void UpdatePublisherVideoSsrc(uint32_t ssrc);

  /**
   * @brief 通知媒体包生成（由 WebrtcTransport 调用，用于 webrtc2rtmp）
   */
  void OnMediaPacket(MediaPacket::Pointer packet);

  /**
   * @brief 通知 RTP 包到达（由 WebrtcTransport 调用，用于 webrtc2webrtc 中继模式直接转发）
   * @param data RTP 包数据（已 SRTP 解密，未加密）
   * @param size RTP 包大小
   */
  void OnRtpPacket(const uint8_t* data, size_t size);

  /**
   * @brief 通知媒体源结束（由 WebrtcTransport 调用）
   */
  void OnMediaSourceEnd();

 private:
  std::string stream_id_;
  std::weak_ptr<WebrtcTransport> publisher_;
  
  mutable std::shared_mutex observers_mutex_;  // mutable 允许在 const 方法中锁定
  std::list<Observer*> observers_;
  
  // webrtc2webrtc 中继模式：直接转发 RTP 包的观察者列表
  mutable std::shared_mutex rtp_observers_mutex_;
  std::list<RtpObserver*> rtp_observers_;
  
  // webrtc2webrtc 中继模式：不使用 GOP 缓存，直接转发
  
  std::atomic<uint64_t> video_packet_count_{0};
  std::atomic<uint64_t> audio_packet_count_{0};
  
  // 推流端的视频 SSRC（从第一个 RTP 包中提取，用于同步 Answer SDP 中的 SSRC）
  std::atomic<uint32_t> publisher_video_ssrc_{0};
};

