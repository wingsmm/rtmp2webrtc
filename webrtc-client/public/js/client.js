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
  }

  /**
   * 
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

  close() {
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
    
    // 监听连接状态变化
    this.pc.onconnectionstatechange = () => {
      console.log("WebRTC: connectionState changed to:", this.pc.connectionState);
    };
    
    // 监听 ICE 连接状态变化
    this.pc.oniceconnectionstatechange = () => {
      console.log("WebRTC: iceConnectionState changed to:", this.pc.iceConnectionState);
    };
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