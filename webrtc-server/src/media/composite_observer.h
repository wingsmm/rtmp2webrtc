#pragma once

#include "media/media_packet.h"
#include "transport/webrtc_transport.h"
#include "rtmp/rtmp_pusher.h"
#include "recorder/file_recorder.h"

// 复合观察者：同时支持 RTMP 推流和文件录制
class CompositeObserver : public WebrtcTransport::RtpReceiverObserver {
 public:
  CompositeObserver(RtmpPusher* pusher) : pusher_(pusher), recorder_(nullptr) {}
  
  void SetRecorder(FileRecorder* recorder) {
    recorder_ = recorder;
  }
  
  void OnRtpMediaPacket(MediaPacket::Pointer packet) override {
    // 【修复】先录制后推流，确保录制数据完整（不受推流错误影响）
    if (recorder_) {
      recorder_->OnRtpMediaPacket(packet);
    }
    if (pusher_) {
      pusher_->OnRtpMediaPacket(packet);
    }
  }
  
 private:
  RtmpPusher* pusher_;
  FileRecorder* recorder_{nullptr};
};

