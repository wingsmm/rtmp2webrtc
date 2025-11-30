// EventDispatcher 类定义（如果 client.js 已加载则不需要）
if (typeof EventDispatcher === 'undefined') {
  class EventDispatcher {
    constructor() {
      this.eventListeners = {};
    }

    addEventListener(eventType, listener) {
      if (this.eventListeners[eventType] === undefined) {
        this.eventListeners[eventType] = [];
      }
      this.eventListeners[eventType].push(listener);
    }

    removeEventListener(eventType, listener) {
      if (!this.eventListeners[eventType]) {
        return;
      }
      const index = this.eventListeners[eventType].indexOf(listener);
      if (index !== -1) {
        this.eventListeners[eventType].splice(index, 1);
      }
    }

    clearEventListener(eventType) {
      this.eventListeners[eventType] = [];
    }

    dispatchEvent(event) {
      if (!this.eventListeners[event.type]) {
        return;
      }
      this.eventListeners[event.type].forEach((listener) => {
        listener(event);
      });
    }
  }
  window.EventDispatcher = EventDispatcher;
}

class WebrtcPublisher extends EventDispatcher {
  constructor(signallingServerIp, signallingServerPort) {
    super();
    this.pc = null;
    this.signallingServerIp = signallingServerIp;
    this.signallingServerPort = signallingServerPort;
    this.localStream = null;
    this.statsInterval_ = null;  // 统计定时器 ID
    this.trackMonitorInterval_ = null;  // track 状态监控定时器 ID
    this.videoTrack_ = null;  // 视频轨道引用（用于 getStats）
    this.allTracks_ = [];  // 所有轨道引用（用于状态监控）
    this.getStatsEnabled_ = true;  // getStats 是否可用（失败后禁用）
    this.streamId_ = null;  // webrtc2webrtc 推流的 streamId
  }

  /**
   * 发布媒体流到 RTMP 服务器
   * @param {MediaStream} stream - 要发布的媒体流（屏幕共享或摄像头）
   * @param {string} rtmpUrl - RTMP 推流地址
   */
  async publish(stream, rtmpUrl) {
    if (!stream) {
      throw new Error('Stream is required');
    }

    if (!rtmpUrl || rtmpUrl.trim() === '') {
      throw new Error('RTMP URL is required');
    }

    this.localStream = stream;
    console.log('[W2R_DEBUG] WebRTC Publisher: Starting publish, RTMP URL:', rtmpUrl);
    console.log('[W2R_DEBUG] WebRTC Publisher: Stream tracks:', stream.getTracks());

    // 创建 RTCPeerConnection
    this.pc = new RTCPeerConnection(null);
    console.log('[W2R_DEBUG] WebRTC Publisher: RTCPeerConnection created');

    // 【关键修复】参考拉流端的实现，使用 addTransceiver 替代 addTrack
    // 这样可以在添加轨道前设置 codec preferences
    stream.getTracks().forEach(track => {
      console.log('[W2R_DEBUG] WebRTC Publisher: Adding track:', track.kind, track.id, 
                  'enabled:', track.enabled, 'readyState:', track.readyState, 'muted:', track.muted);
      
      // 强制启用 track（确保数据发送）
      if (!track.enabled) {
        console.warn('[W2R_DEBUG] WebRTC Publisher: Track is disabled, enabling it:', track.kind, track.id);
        track.enabled = true;
      }
      
      // 使用 addTrack
      this.pc.addTrack(track, stream);
      
      // 保存轨道引用
      this.allTracks_.push(track);
      if (track.kind === 'video') {
        this.videoTrack_ = track;
      }
      
      // 监听轨道状态变化
      track.onended = () => {
        console.log('[W2R_DEBUG] WebRTC Publisher: Track ended:', track.kind, track.id);
      };
      track.onmute = () => {
        console.warn('[W2R_DEBUG] WebRTC Publisher: Track muted:', track.kind, track.id);
        // track 被静音时，检查是否需要重新启用
        if (!track.enabled) {
          console.warn('[W2R_DEBUG] WebRTC Publisher: Track disabled after mute, re-enabling:', track.kind, track.id);
          track.enabled = true;
        }
      };
      track.onunmute = () => {
        console.log('[W2R_DEBUG] WebRTC Publisher: Track unmuted:', track.kind, track.id);
        // track 取消静音时，确保启用
        if (!track.enabled) {
          console.warn('[W2R_DEBUG] WebRTC Publisher: Track disabled after unmute, enabling:', track.kind, track.id);
          track.enabled = true;
        }
      };
    });
    
    // 验证所有 track 都已启用
    const disabledTracks = this.allTracks_.filter(t => !t.enabled);
    if (disabledTracks.length > 0) {
      console.warn('[W2R_DEBUG] WebRTC Publisher: Found disabled tracks, enabling them:', 
                   disabledTracks.map(t => `${t.kind}:${t.id}`).join(', '));
      disabledTracks.forEach(track => {
        track.enabled = true;
      });
    }

    // 创建 offer（发送端）
    const offer = await this.pc.createOffer({
      offerToReceiveAudio: false,
      offerToReceiveVideo: false
    });
    
    // 【简化方案】不修改 Offer SDP，让服务器接受所有 H.264 payload types
    // Chrome 会无视 SDP 修改，所以服务器端处理更可靠
    let modifiedSdp = offer.sdp;
    console.log('[W2R_DEBUG] WebRTC Publisher: Using original SDP (no modification)');
    
    /* 注释掉SDP修改逻辑
    try {
      const lines = modifiedSdp.split('\r\n');
      const h264PayloadTypes = new Set();
      const rtxPayloadTypes = new Map(); // payload -> apt (associated payload)
      let videoMediaLineIndex = -1;
      const filteredLines = [];
      let inVideoSection = false;
      
      // 第一遍：找出所有 H.264 和 RTX 的 payload types，并记录 H.264 的 profile
      const h264Profiles = new Map(); // payload type -> profile-level-id
      
      for (let i = 0; i < lines.length; i++) {
        const line = lines[i];
        if (line.startsWith('m=video')) {
          inVideoSection = true;
          videoMediaLineIndex = i;
        } else if (line.startsWith('m=')) {
          inVideoSection = false;
        }
        
        if (inVideoSection && line.startsWith('a=rtpmap:')) {
          const match = line.match(/a=rtpmap:(\d+)\s+(\w+)\//);
          if (match) {
            const payloadType = match[1];
            const codecName = match[2].toUpperCase();
            if (codecName === 'H264') {
              h264PayloadTypes.add(payloadType);
            } else if (codecName === 'RTX') {
              rtxPayloadTypes.set(payloadType, null); // 稍后从 fmtp 中获取 apt
            }
          }
        }
        
        // 从 fmtp 中获取 RTX 的 apt 和 H.264 的 profile-level-id
        // fmtp 格式：a=fmtp:97 apt=96 或 a=fmtp:103 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f
        if (inVideoSection && line.startsWith('a=fmtp:')) {
          const match = line.match(/a=fmtp:(\d+)\s+(.+)/);
          if (match) {
            const payloadType = match[1];
            const config = match[2];
            
            // 提取 RTX 的 apt 值
            const aptMatch = config.match(/apt=(\d+)/);
            if (aptMatch && rtxPayloadTypes.has(payloadType)) {
              const apt = aptMatch[1];
              if (h264PayloadTypes.has(apt)) {
                rtxPayloadTypes.set(payloadType, apt);
              }
            }
            
            // 提取 H.264 的 profile-level-id
            const profileMatch = config.match(/profile-level-id=([0-9a-fA-F]{6})/);
            if (profileMatch && h264PayloadTypes.has(payloadType)) {
              h264Profiles.set(payloadType, profileMatch[1]);
            }
          }
        }
      }
      
      // 【关键修复】优先选择 Baseline Profile (42xxxx) 的 H.264 payload type
      // 原因：浏览器通常只支持 Constrained Baseline Profile，不支持 Main Profile (4dxxxx)
      const h264PayloadsArray = Array.from(h264PayloadTypes).sort((a, b) => parseInt(a) - parseInt(b));
      
      // 优先选择 Baseline Profile (profile-level-id 以 42 开头)
      let firstH264Payload = null;
      for (const pt of h264PayloadsArray) {
        const profile = h264Profiles.get(pt);
        if (profile && profile.startsWith('42')) {
          firstH264Payload = pt;
          console.log('[W2R_DEBUG] WebRTC Publisher: Found Baseline Profile H.264:', pt, 'profile:', profile);
          break;
        }
      }
      
      // 如果没有找到 Baseline Profile，则选择第一个
      if (!firstH264Payload && h264PayloadsArray.length > 0) {
        firstH264Payload = h264PayloadsArray[0];
        console.warn('[W2R_DEBUG] WebRTC Publisher: No Baseline Profile H.264 found, using first:', firstH264Payload, 'profile:', h264Profiles.get(firstH264Payload));
      }
      
      // 【修复】反向查找 RTX：rtxPayloadTypes 的 value 是 apt，key 是 RTX payload type
      let firstH264RtxPayload = null;
      if (firstH264Payload) {
        for (const [rtxPt, apt] of rtxPayloadTypes.entries()) {
          if (apt === firstH264Payload) {
            firstH264RtxPayload = rtxPt;
            break;
          }
        }
      }
      
      if (!firstH264Payload) {
        console.error('[W2R_DEBUG] WebRTC Publisher: No H.264 payload type found in offer!');
        throw new Error('No H.264 codec available');
      }
      
      console.log('[W2R_DEBUG] WebRTC Publisher: Selected H.264 payload type:', firstH264Payload, 'profile:', h264Profiles.get(firstH264Payload));
      if (firstH264RtxPayload) {
        console.log('[W2R_DEBUG] WebRTC Publisher: Corresponding RTX payload type:', firstH264RtxPayload);
      }
      const droppedPayloads = h264PayloadsArray.filter(pt => pt !== firstH264Payload);
      if (droppedPayloads.length > 0) {
        console.log('[W2R_DEBUG] WebRTC Publisher: Will drop other H.264 payload types:', droppedPayloads.map(pt => `${pt}(${h264Profiles.get(pt)})`).join(', '));
      }
      
      // 第二遍：只保留选中的 H.264 (103) 和对应的 RTX (104) 的配置
      // 【关键】必须删除其他 H.264 的配置，否则浏览器还是会用它们
      inVideoSection = false;
      for (let i = 0; i < lines.length; i++) {
        const line = lines[i];
        let shouldKeep = true;
        
        if (line.startsWith('m=video')) {
          inVideoSection = true;
          videoMediaLineIndex = i;
        } else if (line.startsWith('m=')) {
          inVideoSection = false;
        }
        
        // 只在视频部分检查 codec 相关的行
        if (inVideoSection) {
          // 检查 rtpmap 行
          if (line.startsWith('a=rtpmap:')) {
            const match = line.match(/a=rtpmap:(\d+)\s+(\w+)\//);
            if (match) {
              const payloadType = match[1];
              const codecName = match[2].toUpperCase();
              // 只保留选中的 H.264 和对应的 RTX，删除其他所有 H.264
              if (codecName === 'H264') {
                shouldKeep = (payloadType === firstH264Payload);
              } else if (codecName === 'RTX') {
                shouldKeep = (payloadType === firstH264RtxPayload);
              }
            }
          }
          // 检查 fmtp 行
          else if (line.startsWith('a=fmtp:')) {
            const match = line.match(/a=fmtp:(\d+)/);
            if (match) {
              const payloadType = match[1];
              // 检查是否是其他 H.264 或 RTX 的 fmtp
              if (h264PayloadTypes.has(payloadType) || rtxPayloadTypes.has(payloadType)) {
                shouldKeep = (payloadType === firstH264Payload || payloadType === firstH264RtxPayload);
              }
            }
          }
          // 检查 rtcp-fb 行
          else if (line.startsWith('a=rtcp-fb:')) {
            const match = line.match(/a=rtcp-fb:(\d+)/);
            if (match) {
              const payloadType = match[1];
              // 检查是否是其他 H.264 或 RTX 的 rtcp-fb
              if (h264PayloadTypes.has(payloadType) || rtxPayloadTypes.has(payloadType)) {
                shouldKeep = (payloadType === firstH264Payload || payloadType === firstH264RtxPayload);
              }
            }
          }
          // 其他所有行都保留（如 a=sendonly, a=rtcp-mux, a=extmap 等）
        }
        
        if (shouldKeep) {
          filteredLines.push(line);
        } else if (inVideoSection) {
          console.log('[W2R_DEBUG] WebRTC Publisher: Removing line:', line.substring(0, 80));
        }
      }
      
      // 第三遍：修改 m=video 行，只包含选中的 H.264 payload type
      // 【关键】m=video 行也只能有 103 和 104，不能有其他 H.264
      for (let i = 0; i < filteredLines.length; i++) {
        if (filteredLines[i].startsWith('m=video')) {
          const parts = filteredLines[i].split(' ');
          const header = parts.slice(0, 3).join(' '); // "m=video 9 UDP/TLS/RTP/SAVPF"
          const originalPayloads = parts.slice(3);
          
          // 只保留选中的 H.264 + RTX，以及非 H.264 的其他 codecs (VP8, VP9, AV1 等)
          const newPayloads = [firstH264Payload];
          if (firstH264RtxPayload) {
            newPayloads.push(firstH264RtxPayload);
          }
          
          // 添加非 H.264 的 payload types
          for (const pt of originalPayloads) {
            // 跳过所有 H.264 和它们的 RTX
            if (!h264PayloadTypes.has(pt) && !rtxPayloadTypes.has(pt)) {
              newPayloads.push(pt);
            }
          }
          
          filteredLines[i] = header + ' ' + newPayloads.join(' ');
          console.log('[W2R_DEBUG] WebRTC Publisher: Modified m=video line (ONLY selected H.264):', filteredLines[i]);
          break;
        }
      }
      
      modifiedSdp = filteredLines.join('\r\n');
      console.log('[W2R_DEBUG] WebRTC Publisher: SDP modified to only include H.264 codecs');
    } catch (error) {
      console.warn('[W2R_DEBUG] WebRTC Publisher: Failed to modify SDP for H.264 preference:', error);
      // 如果修改失败，使用原始 SDP
      modifiedSdp = offer.sdp;
    }
    */ // 结束SDP修改注释
    
    // 使用原始 SDP（不修改）
    await this.pc.setLocalDescription(offer);
    console.log('[W2R_DEBUG] WebRTC Publisher: Offer created, SDP length:', offer.sdp.length);
    console.log('[W2R_DEBUG] WebRTC Publisher: Offer SDP (first 200 chars):', offer.sdp.substring(0, 200));

    // 发送到服务器
    const addr = `http://${this.signallingServerIp}:${this.signallingServerPort}/publish`;
    console.log('[W2R_DEBUG] WebRTC Publisher: Sending request to:', addr);
    let res;
    try {
      res = await this._makeAjaxCall('POST', {
        offer: offer.sdp,  // 【关键修复】发送修改后的 SDP，而不是原始 SDP
        rtmpUrl: rtmpUrl
      }, addr);
      console.log('[W2R_DEBUG] WebRTC Publisher: Server response received, error:', res.error);
    } catch (error) {
      console.error('[W2R_DEBUG] WebRTC Publisher: Network error:', error);
      const errorMsg = { 
        message: 'Network error', 
        detail: 'Failed to connect to server: ' + (error.message || error) 
      };
      super.dispatchEvent({ type: 'onerror', data: errorMsg });
      throw error;
    }

    if (res.error) {
      console.error('WebRTC Publisher: Server error:', res);
      super.dispatchEvent({ type: 'onerror', data: res });
      throw new Error(res.message || 'Publishing failed');
    }

    const answer = res.data ? res.data.answer : res.answer;
    const pusherId = res.data ? res.data.pusherId : res.pusherId;
    console.log('[W2R_DEBUG] WebRTC Publisher: Got answer, pusherId:', pusherId);
    console.log('[W2R_DEBUG] WebRTC Publisher: Answer SDP length:', answer ? answer.length : 0);
    if (answer) {
      console.log('[W2R_DEBUG] WebRTC Publisher: Answer SDP (first 200 chars):', answer.substring(0, 200));
    }
    
    if (!answer) {
      const errorMsg = { message: 'Invalid server response: missing answer' };
      super.dispatchEvent({ type: 'onerror', data: errorMsg });
      throw new Error('Invalid server response: missing answer');
    }

    // 设置远程描述
    await this._gotAnswer(answer);
    
    console.log('[W2R_DEBUG] WebRTC Publisher: Publishing started successfully');
    super.dispatchEvent({ 
      type: 'onpublish', 
      data: { pusherId: pusherId } 
    });
  }

  /**
   * 发布 WebRTC 流到 WebRTC 媒体源（webrtc2webrtc 推流端）
   * @param {MediaStream} stream - 媒体流
   * @param {string} streamId - 流 ID（可选，为空则服务器自动生成）
   */
  async publishRelay(stream, streamId = '') {
    if (!stream) {
      throw new Error('Stream is required');
    }

    this.localStream = stream;
    console.log('[W2R_DEBUG] WebRTC Publisher: Starting relay publish, streamId:', streamId || '(auto)');
    console.log('[W2R_DEBUG] WebRTC Publisher: Stream tracks:', stream.getTracks());

    this.pc = new RTCPeerConnection(null);
    this.pc.onicecandidate = (event) => {
      if (event.candidate) {
        console.log('[W2R_DEBUG] WebRTC Publisher: Local ICE candidate:', event.candidate.candidate);
      } else {
        console.log('[W2R_DEBUG] WebRTC Publisher: ICE gathering complete');
      }
    };

    this.pc.oniceconnectionstatechange = () => {
      console.log('[W2R_DEBUG] WebRTC Publisher: iceConnectionState changed to:', this.pc.iceConnectionState);
    };

    this.pc.onconnectionstatechange = () => {
      console.log('[W2R_DEBUG] WebRTC Publisher: connectionState changed to:', this.pc.connectionState);
    };

    stream.getTracks().forEach(track => {
      console.log('[W2R_DEBUG] WebRTC Publisher: Adding track:', track.kind, track.id, 'enabled:', track.enabled, 'readyState:', track.readyState, 'muted:', track.muted);
      this.pc.addTrack(track, stream);
    });

    const offer = await this.pc.createOffer();
    console.log('[W2R_DEBUG] WebRTC Publisher: Offer created, SDP length:', offer.sdp.length);
    console.log('[W2R_DEBUG] WebRTC Publisher: Offer SDP (first 200 chars):', offer.sdp.substring(0, 200));
    await this.pc.setLocalDescription(offer);

    // 发送到服务器
    const addr = `http://${this.signallingServerIp}:${this.signallingServerPort}/relay/publish`;
    console.log('[W2R_DEBUG] WebRTC Publisher: Sending request to:', addr);
    let res;
    try {
      const requestBody = { offer: offer.sdp };
      if (streamId) {
        requestBody.streamId = streamId;
      }
      res = await this._makeAjaxCall('POST', requestBody, addr);
      console.log('[W2R_DEBUG] WebRTC Publisher: Server response received, error:', res.error);
    } catch (error) {
      console.error('[W2R_DEBUG] WebRTC Publisher: Network error:', error);
      const errorMsg = { 
        message: 'Network error', 
        detail: 'Failed to connect to server: ' + (error.message || error) 
      };
      super.dispatchEvent({ type: 'onerror', data: errorMsg });
      throw error;
    }

    if (res.error) {
      console.error('WebRTC Publisher: Server error:', res);
      super.dispatchEvent({ type: 'onerror', data: res });
      throw new Error(res.message || 'Relay publishing failed');
    }

    const answer = res.data ? res.data.answer : res.answer;
    const receivedStreamId = res.data ? res.data.streamId : res.streamId;
    console.log('[W2R_DEBUG] WebRTC Publisher: Got answer, streamId:', receivedStreamId);

    if (!answer) {
      throw new Error('No answer received from server');
    }

    await this._gotAnswer(answer);
    console.log('[W2R_DEBUG] WebRTC Publisher: Relay publishing started successfully');
    
    // 保存 streamId
    this.streamId_ = receivedStreamId;
    
    // 触发 onpublish 事件，传递 streamId
    super.dispatchEvent({ type: 'onpublish', data: { streamId: receivedStreamId } });
  }

  async close() {
    // 如果是 webrtc2webrtc 推流，先调用停止接口
    if (this.streamId_) {
      try {
        const addr = `http://${this.signallingServerIp}:${this.signallingServerPort}/relay/publish/stop`;
        console.log('WebRTC Publisher: Calling stop publish API, streamId:', this.streamId_);
        await this._makeAjaxCall('POST', { streamId: this.streamId_ }, addr);
        console.log('WebRTC Publisher: Stop publish API called successfully');
      } catch (error) {
        console.warn('WebRTC Publisher: Failed to call stop publish API:', error);
        // 即使 API 调用失败，也继续关闭 PeerConnection
      }
      this.streamId_ = null;
    }
    
    // 清理统计定时器
    if (this.statsInterval_) {
      clearInterval(this.statsInterval_);
      this.statsInterval_ = null;
    }
    
    // 清理 track 监控定时器
    if (this.trackMonitorInterval_) {
      clearInterval(this.trackMonitorInterval_);
      this.trackMonitorInterval_ = null;
    }
    
    if (this.pc) {
      console.log('WebRTC Publisher: Closing RTCPeerConnection');
      
      // 注意：不再自动停止轨道，因为屏幕共享和推流已分离
      // 屏幕共享流的生命周期由页面控制，推流只负责 WebRTC 连接
      this.localStream = null;
      this.allTracks_ = [];

      this.pc.close();
      this.pc = null;
      console.log('WebRTC Publisher: RTCPeerConnection closed');
    } else {
      console.log('WebRTC Publisher: RTCPeerConnection already closed or not initialized');
    }
  }

  async _gotAnswer(answer) {
    console.log('[W2R_DEBUG] WebRTC Publisher: Setting remote description (answer)');
    const desc = new RTCSessionDescription({
      type: 'answer',
      sdp: answer
    });
    
    await this.pc.setRemoteDescription(desc);
    console.log('[W2R_DEBUG] WebRTC Publisher: setRemoteDescription completed');
    console.log('[W2R_DEBUG] WebRTC Publisher: connectionState:', this.pc.connectionState);
    console.log('[W2R_DEBUG] WebRTC Publisher: iceConnectionState:', this.pc.iceConnectionState);
    
    // 设置远程描述后，再次确保所有 track 都已启用
    this.allTracks_.forEach(track => {
      if (!track.enabled) {
        console.warn('[W2R_DEBUG] WebRTC Publisher: Track disabled after setRemoteDescription, enabling:', 
                     track.kind, track.id);
        track.enabled = true;
      }
    });
    
    // 检查 transceiver 状态，确保发送器已配置
    const transceivers = this.pc.getTransceivers();
    console.log('[W2R_DEBUG] WebRTC Publisher: Found', transceivers.length, 'transceivers');
    transceivers.forEach((transceiver, index) => {
      console.log('[W2R_DEBUG] WebRTC Publisher: Transceiver', index, 
                  '- kind:', transceiver.receiver ? transceiver.receiver.track?.kind : 'N/A',
                  '- direction:', transceiver.direction,
                  '- sender:', transceiver.sender ? 'exists' : 'null',
                  '- receiver:', transceiver.receiver ? 'exists' : 'null');
      
      // 确保发送方向正确
      if (transceiver.sender && transceiver.direction !== 'sendonly' && transceiver.direction !== 'sendrecv') {
        console.warn('[W2R_DEBUG] WebRTC Publisher: Transceiver direction is not sendonly/sendrecv:', 
                     transceiver.direction, ', trying to set to sendonly');
        try {
          transceiver.direction = 'sendonly';
        } catch (e) {
          console.warn('[W2R_DEBUG] WebRTC Publisher: Failed to set transceiver direction:', e);
        }
      }
      
      // 检查发送器的 track
      if (transceiver.sender && transceiver.sender.track) {
        console.log('[W2R_DEBUG] WebRTC Publisher: Sender track - kind:', transceiver.sender.track.kind,
                    'id:', transceiver.sender.track.id,
                    'enabled:', transceiver.sender.track.enabled,
                    'readyState:', transceiver.sender.track.readyState,
                    'muted:', transceiver.sender.track.muted);
        
        // 确保发送器的 track 已启用
        if (!transceiver.sender.track.enabled) {
          console.warn('[W2R_DEBUG] WebRTC Publisher: Sender track is disabled, enabling it');
          transceiver.sender.track.enabled = true;
        }
      } else if (transceiver.sender) {
        console.warn('[W2R_DEBUG] WebRTC Publisher: Sender exists but has no track!');
      }
    });

    // 监听连接状态变化
    this.pc.onconnectionstatechange = () => {
      console.log('[W2R_DEBUG] WebRTC Publisher: connectionState changed to:', this.pc.connectionState);
      if (this.pc.connectionState === 'failed' || this.pc.connectionState === 'disconnected') {
        super.dispatchEvent({ 
          type: 'onerror', 
          data: { message: 'Connection ' + this.pc.connectionState } 
        });
      }
    };

    // 监听 ICE 连接状态变化
    this.pc.oniceconnectionstatechange = () => {
      console.log('[W2R_DEBUG] WebRTC Publisher: iceConnectionState changed to:', this.pc.iceConnectionState);
      if (this.pc.iceConnectionState === 'failed') {
        super.dispatchEvent({ 
          type: 'onerror', 
          data: { message: 'ICE connection failed' } 
        });
      }
      
      // 当 ICE 连接建立后，再次检查 transceiver 和 track 状态
      if (this.pc.iceConnectionState === 'connected' || this.pc.iceConnectionState === 'completed') {
        console.log('[W2R_DEBUG] WebRTC Publisher: ICE connected, checking transceiver and track status');
        const transceivers = this.pc.getTransceivers();
        transceivers.forEach((transceiver, index) => {
          if (transceiver.sender && transceiver.sender.track) {
            const track = transceiver.sender.track;
            console.log('[W2R_DEBUG] WebRTC Publisher: After ICE connected - Sender track:', 
                       'kind:', track.kind,
                       'enabled:', track.enabled,
                       'readyState:', track.readyState,
                       'muted:', track.muted);
            
            // 强制启用 track
            if (!track.enabled) {
              console.warn('[W2R_DEBUG] WebRTC Publisher: Track disabled after ICE connected, enabling');
              track.enabled = true;
            }
            
            // 警告：如果 track 是 muted 状态，浏览器可能不会发送数据
            if (track.muted) {
              console.warn('[W2R_DEBUG] WebRTC Publisher: WARNING - Track is muted! Browser may not send data. ' +
                          'This is usually temporary for screen sharing. Try moving the mouse or changing the screen content.');
            }
          }
        });
        
        // 等待一段时间后再次检查，看看 track 是否自动 unmuted
        setTimeout(() => {
          const transceivers = this.pc.getTransceivers();
          transceivers.forEach((transceiver) => {
            if (transceiver.sender && transceiver.sender.track) {
              const track = transceiver.sender.track;
              if (track.muted) {
                console.warn('[W2R_DEBUG] WebRTC Publisher: Track still muted after 3 seconds. ' +
                            'This may prevent data transmission. Consider refreshing the page or re-sharing the screen.');
              } else {
                console.log('[W2R_DEBUG] WebRTC Publisher: Track unmuted automatically');
              }
            }
          });
        }, 3000);
      }
    };

    // 监听 ICE 候选
    this.pc.onicecandidate = (event) => {
      if (event.candidate) {
        console.log('[W2R_DEBUG] WebRTC Publisher: ICE candidate:', event.candidate.candidate);
      } else {
        console.log('[W2R_DEBUG] WebRTC Publisher: ICE gathering complete');
      }
    };
    
    // 启动 track 状态监控（定期检查并确保 track 启用）
    this.trackMonitorInterval_ = setInterval(() => {
      if (!this.pc || !this.allTracks_ || this.allTracks_.length === 0) {
        return;
      }
      
      let hasDisabledTrack = false;
      this.allTracks_.forEach(track => {
        const trackInfo = {
          kind: track.kind,
          id: track.id,
          enabled: track.enabled,
          readyState: track.readyState,
          muted: track.muted
        };
        
        if (!track.enabled) {
          hasDisabledTrack = true;
          console.warn('[W2R_DEBUG] WebRTC Publisher: Track monitor found disabled track:', trackInfo);
          track.enabled = true;
          console.log('[W2R_DEBUG] WebRTC Publisher: Track monitor re-enabled track:', track.kind, track.id);
        }
        
        // 每 10 秒打印一次 track 状态（用于调试）
        if (Math.random() < 0.1) {  // 10% 概率打印，避免日志过多
          console.log('[W2R_DEBUG] WebRTC Publisher: Track status:', trackInfo);
        }
      });
      
      if (hasDisabledTrack) {
        console.warn('[W2R_DEBUG] WebRTC Publisher: Track monitor detected and fixed disabled tracks');
      }
    }, 2000);  // 每 2 秒检查一次

    // 监听发送统计（用于调试）
    // 注意：由于 adapter.js 的兼容性问题，暂时禁用 getStats 功能
    // 如果需要统计信息，可以等待连接建立后通过其他方式获取
    let statsInterval = setInterval(() => {
      // 暂时禁用 getStats，避免 adapter.js 兼容性问题
      // 如果确实需要统计信息，可以在连接建立后通过服务器端日志查看
      return;
      
      // 以下代码保留但不会执行，供将来需要时使用
      if (!this.getStatsEnabled_ || !this.pc) {
        return;
      }
      
      try {
        // 直接使用 Chrome/Edge 原生 API（需要绕过 adapter.js）
        // 由于 adapter.js 已包装所有方法，暂时禁用此功能
        this.getStatsEnabled_ = false;
        return;
        
        if (!statsPromise || typeof statsPromise.then !== 'function') {
          this.getStatsEnabled_ = false;
          console.warn('[W2R_DEBUG] WebRTC Publisher: getStats returned invalid promise, disabling stats');
          return;
        }
        
        statsPromise.then(stats => {
          let hasVideoStats = false;
          let allStats = [];
          
          // 处理统计信息：可能是 Map（新版 Chrome）或对象（旧版或 adapter.js 转换后）
          if (stats && typeof stats.forEach === 'function') {
            // Chrome 新版 API：RTCStatsReport 是 Map 类型
            stats.forEach((report, id) => {
              allStats.push({
                type: report.type,
                id: id,
                mediaType: report.mediaType || 'N/A',
                kind: report.kind || 'N/A'
              });
              
              if (report.type === 'outbound-rtp' && report.mediaType === 'video') {
                hasVideoStats = true;
                console.log('[W2R_DEBUG] WebRTC Publisher: Video stats - packetsSent:', report.packetsSent || 0, 
                           'bytesSent:', report.bytesSent || 0, 
                           'framesEncoded:', report.framesEncoded || 'N/A',
                           'framesSent:', report.framesSent || 'N/A',
                           'keyFramesEncoded:', report.keyFramesEncoded || 'N/A',
                           'totalEncodeTime:', report.totalEncodeTime || 'N/A');
              }
              
              // 检查发送器状态
              if (report.type === 'sender' && report.trackId) {
                console.log('[W2R_DEBUG] WebRTC Publisher: Sender stats - trackId:', report.trackId,
                           'framesCaptured:', report.framesCaptured || 'N/A',
                           'framesSent:', report.framesSent || 'N/A');
              }
            });
          } else {
            // 对象格式（旧版 Chrome 或 adapter.js 转换后）
            const statsObj = stats || {};
            Object.values(statsObj).forEach(report => {
              if (report && report.type) {
                allStats.push({
                  type: report.type,
                  id: report.id || 'N/A',
                  mediaType: report.mediaType || 'N/A',
                  kind: report.kind || 'N/A'
                });
                
                if (report.type === 'outbound-rtp' && report.mediaType === 'video') {
                  hasVideoStats = true;
                  console.log('[W2R_DEBUG] WebRTC Publisher: Video stats - packetsSent:', report.packetsSent || 0, 
                             'bytesSent:', report.bytesSent || 0, 
                             'framesEncoded:', report.framesEncoded || 'N/A',
                             'framesSent:', report.framesSent || 'N/A',
                             'keyFramesEncoded:', report.keyFramesEncoded || 'N/A',
                             'totalEncodeTime:', report.totalEncodeTime || 'N/A');
                }
                
                // 检查发送器状态
                if (report.type === 'sender' && report.trackId) {
                  console.log('[W2R_DEBUG] WebRTC Publisher: Sender stats - trackId:', report.trackId,
                             'framesCaptured:', report.framesCaptured || 'N/A',
                             'framesSent:', report.framesSent || 'N/A');
                }
              }
            });
          }
          
          if (!hasVideoStats && allStats.length > 0) {
            console.warn('[W2R_DEBUG] WebRTC Publisher: No video outbound-rtp stats found');
            console.log('[W2R_DEBUG] WebRTC Publisher: Available stats types:', 
                       allStats.map(s => `${s.type}(${s.mediaType || s.kind})`).join(', '));
          }
        }).catch(err => {
          // getStats 失败，禁用后续调用
          this.getStatsEnabled_ = false;
          console.warn('[W2R_DEBUG] WebRTC Publisher: getStats failed, disabling stats:', err.message);
        });
      } catch (err) {
        // 调用 getStats 时立即抛出错误，禁用后续调用
        this.getStatsEnabled_ = false;
        console.warn('[W2R_DEBUG] WebRTC Publisher: getStats threw error, disabling stats:', err.message);
      }
    }, 5000);  // 每 5 秒检查一次
    
    // 保存 interval ID，以便在 close 时清理
    this.statsInterval_ = statsInterval;
  }

  _makeAjaxCall(methodType, body, url) {
    return new Promise((resolve, reject) => {
      const xhr = new XMLHttpRequest();
      
      xhr.onreadystatechange = function () {
        if (xhr.readyState === 4) {
          if (xhr.status === 200) {
            let resp;
            try {
              resp = JSON.parse(xhr.responseText);
            } catch (e) {
              resp = { 
                error: true, 
                message: 'Invalid JSON response', 
                detail: e.message 
              };
            }
            resolve(resp);
          } else {
            let errorResp = { 
              error: true, 
              message: 'HTTP error', 
              code: xhr.status 
            };
            try {
              const parsed = JSON.parse(xhr.responseText);
              if (parsed.message) errorResp.message = parsed.message;
              if (parsed.detail) errorResp.detail = parsed.detail;
              if (parsed.code !== undefined) errorResp.code = parsed.code;
            } catch (e) {
              errorResp.detail = 'Status: ' + xhr.status + ' ' + xhr.statusText;
            }
            resolve(errorResp);
          }
        }
      };

      xhr.onerror = function () {
        reject(new Error('Network error'));
      };

      xhr.open(methodType, url, true);
      xhr.setRequestHeader('Content-Type', 'application/json');
      
      if (body !== undefined) {
        console.log('WebRTC Publisher: Sending request:', JSON.stringify(body, null, 2));
        xhr.send(JSON.stringify(body));
      } else {
        xhr.send();
      }
    });
  }
}


