class EventDispatcher {
  constructor() {
    this.eventListeners = {};
  }

  addEventListener(eventType, listener) {
    if (this.eventListeners[eventType] === undefined) {
      this.eventListeners[eventType] = [];
    }
    this.eventListeners[eventType].push(listener);
  };

  removeEventListener(eventType, listener) {
    if (!this.eventListeners[eventType]) {
      return;
    }
    const index = this.eventListeners[eventType].indexOf(listener);
    if (index !== -1) {
      this.eventListeners[eventType].splice(index, 1);
    }
  };

  clearEventListener(eventType) {
    this.eventListeners[eventType] = [];
  };

  dispatchEvent(event) {
    if (!this.eventListeners[event.type]) {
      return;
    }
    this.eventListeners[event.type].map(function (listener) {
      listener(event);
    });
  };
};

class WebrtcStreamClient extends EventDispatcher {
  constructor(signallingServerIp, signallingServerPort) {
    super();
    this.pc = null;
    this.signallingServerIp = signallingServerIp;
    this.signallingServerPort = signallingServerPort;
    this.streamId_ = null;  // webrtc2webrtc 拉流的 streamId
  }

  /**
   * 连接到 RTMP 拉流源（webrtc2rtmp）
   * @param {*} streamId 
   */
  async connect(streamId) {
    console.log("Frontend: WebRTC client connecting, streamId:", streamId);
    this.pc = new RTCPeerConnection(null);
    this.pc.addTransceiver("video", { direction: "recvonly" });
    this.pc.addTransceiver("audio", { direction: "recvonly" });
    this.pc.onaddstream = this._onaddstream.bind(this);
    const offer = await this.pc.createOffer();
    await this.pc.setLocalDescription(offer);
    console.log("Frontend: WebRTC offer created, sending to server");

    var addr = "http://" + this.signallingServerIp + ":" + this.signallingServerPort + "/play";
    let res;
    try {
      res = await this._makeAjaxCall('POST', { streamId: streamId, offer: offer.sdp }, addr);
    } catch (error) {
      const errorMsg = { message: 'Network error', detail: 'Failed to connect to server' };
      super.dispatchEvent({ type: "onerror", data: errorMsg });
      throw error;
    }

    if (!res.error) {
      console.log("Frontend: WebRTC connection established successfully");
      var answer = res.data ? res.data.answer : res.answer;
      this._gotAnswer(answer);
    } else {
      console.error("Frontend: WebRTC connection failed", res);
      super.dispatchEvent({ type: "onerror", data: res });
      throw new Error(res.message || 'WebRTC connection failed');
    }
  }

  /**
   * 连接到 WebRTC 媒体源（webrtc2webrtc 拉流端）
   * @param {*} streamId 
   */
  async connectRelay(streamId) {
    console.log("Frontend: WebRTC relay client connecting, streamId:", streamId);
    this.pc = new RTCPeerConnection(null);
    
    // 设置事件监听器（在创建 offer 之前设置，以便捕获所有状态变化）
    // 使用 ontrack（现代浏览器推荐）和 onaddstream（兼容旧浏览器）
    this.pc.ontrack = (event) => {
      console.log("WebRTC: ontrack event triggered, track:", event.track);
      if (event.streams && event.streams.length > 0) {
        const stream = event.streams[0];
        console.log("WebRTC: ontrack stream:", stream);
        this._onaddstream({ stream: stream });
      } else {
        // 如果没有 streams，创建一个新的 MediaStream
        const stream = new MediaStream([event.track]);
        console.log("WebRTC: ontrack created new stream:", stream);
        this._onaddstream({ stream: stream });
      }
    };
    this.pc.onaddstream = this._onaddstream.bind(this);  // 保留作为兼容
    
    // 监听 ICE candidate（服务器端使用 ICE Lite，不需要发送 candidate，但需要监听状态）
    this.pc.onicecandidate = (event) => {
      if (event.candidate) {
        console.log("WebRTC: ICE candidate:", event.candidate.candidate);
        // 服务器端使用 ICE Lite，不需要发送 candidate
      } else {
        console.log("WebRTC: ICE gathering complete");
      }
    };
    
    // 监听连接状态变化
    this.pc.onconnectionstatechange = () => {
      console.log("WebRTC: connectionState changed to:", this.pc.connectionState);
      if (this.pc.connectionState === 'failed' || this.pc.connectionState === 'disconnected') {
        console.error("WebRTC: Connection failed or disconnected");
        super.dispatchEvent({ 
          type: "onerror", 
          data: { message: 'WebRTC connection ' + this.pc.connectionState } 
        });
      }
    };
    
    // 监听 ICE 连接状态变化
    this.pc.oniceconnectionstatechange = () => {
      console.log("WebRTC: iceConnectionState changed to:", this.pc.iceConnectionState);
      if (this.pc.iceConnectionState === 'failed') {
        console.error("WebRTC: ICE connection failed");
        super.dispatchEvent({ 
          type: "onerror", 
          data: { message: 'ICE connection failed' } 
        });
      }
    };
    
    this.pc.addTransceiver("video", { direction: "recvonly" });
    this.pc.addTransceiver("audio", { direction: "recvonly" });
    const offer = await this.pc.createOffer();
    await this.pc.setLocalDescription(offer);
    console.log("Frontend: WebRTC relay offer created, sending to server");

    var addr = "http://" + this.signallingServerIp + ":" + this.signallingServerPort + "/relay/play";
    let res;
    try {
      res = await this._makeAjaxCall('POST', { streamId: streamId, offer: offer.sdp }, addr);
    } catch (error) {
      const errorMsg = { message: 'Network error', detail: 'Failed to connect to server' };
      super.dispatchEvent({ type: "onerror", data: errorMsg });
      throw error;
    }

    if (!res.error) {
      console.log("Frontend: WebRTC relay connection established successfully");
      // 保存 streamId
      this.streamId_ = streamId;
      var answer = res.data ? res.data.answer : res.answer;
      await this._gotAnswer(answer);
    } else {
      console.error("Frontend: WebRTC relay connection failed", res);
      super.dispatchEvent({ type: "onerror", data: res });
      throw new Error(res.message || 'WebRTC relay connection failed');
    }
  }

  async close() {
    // 如果是 webrtc2webrtc 拉流，先调用停止接口
    if (this.streamId_) {
      try {
        const addr = `http://${this.signallingServerIp}:${this.signallingServerPort}/relay/play/stop`;
        console.log('WebRTC Client: Calling stop play API, streamId:', this.streamId_);
        await this._makeAjaxCall('POST', { streamId: this.streamId_ }, addr);
        console.log('WebRTC Client: Stop play API called successfully');
      } catch (error) {
        console.warn('WebRTC Client: Failed to call stop play API:', error);
        // 即使 API 调用失败，也继续关闭 PeerConnection
      }
      this.streamId_ = null;
    }
    
    if (this.pc) {
      console.log("Frontend: Closing RTCPeerConnection");
      this.pc.close();
      this.pc = null;
      console.log("Frontend: RTCPeerConnection closed");
    } else {
      console.log("Frontend: RTCPeerConnection already closed or not initialized");
    }
  }

  _onaddstream(event) {
    // onaddstream 事件传递的是 MediaStreamEvent，需要从 event.stream 获取 MediaStream
    const stream = event.stream || event;
    console.log("WebRTC: onaddstream event triggered, stream:", stream);
    if (stream && typeof stream.getTracks === 'function') {
      console.log("WebRTC: stream tracks:", stream.getTracks());
      stream.getTracks().forEach((track, index) => {
        console.log(`WebRTC: track[${index}]: kind=${track.kind}, id=${track.id}, enabled=${track.enabled}, readyState=${track.readyState}`);
      });
    } else {
      console.warn("WebRTC: stream is not a valid MediaStream object:", stream);
    }
    super.dispatchEvent({ type: "onaddstream", data: stream });
  }

  async _gotAnswer(answer) {
    console.log("WebRTC: received answer SDP");
    var desc = new RTCSessionDescription();
    desc.sdp = answer;
    desc.type = 'answer';
    await this.pc.setRemoteDescription(desc);
    console.log("WebRTC: setRemoteDescription completed");
    console.log("WebRTC: connectionState:", this.pc.connectionState);
    console.log("WebRTC: iceConnectionState:", this.pc.iceConnectionState);
    
    // 注意：连接状态监听器已在 connectRelay 中设置，这里不需要重复设置
  }

  _makeAjaxCall(methodType, body, url) {
    let promiseObj = new Promise((resolve, reject) => {
      let xhr = new XMLHttpRequest();
      xhr.onreadystatechange = function () {
        if (xhr.readyState === 4) {
          if (xhr.status === 200) {
            let resp;
            try {
              resp = JSON.parse(xhr.responseText);
            } catch (e) {
              resp = { error: true, message: 'Invalid JSON response', detail: e.message };
            }
            resolve(resp);
          } else {
            let errorResp = { error: true, message: 'HTTP error', code: xhr.status };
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
      }

      xhr.open(methodType, url, true);
      
      // 设置 Content-Type 头（发送 JSON 数据时必需）
      if (body !== undefined) {
        xhr.setRequestHeader('Content-Type', 'application/json');
      }
      
      // 添加错误处理
      xhr.onerror = function () {
        reject(new Error('Network error'));
      };
      
      if (body !== undefined) {
        console.log('[W2R_DEBUG] WebRTC Client: Sending request:', JSON.stringify(body, null, 2));
        xhr.send(JSON.stringify(body));
      } else {
        xhr.send();
      }
    });
    return promiseObj;
  }
};