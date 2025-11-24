#pragma once

#include <cstdint>
#include <string>

namespace webrtc_server {

// API 错误码
enum class ErrorCode : int32_t {
  // 成功
  SUCCESS = 0,
  
  // 通用错误 (1000-1999)
  INVALID_REQUEST = 1000,      // 无效请求
  INVALID_PARAMETER = 1001,    // 参数错误
  JSON_PARSE_ERROR = 1002,     // JSON 解析错误
  METHOD_NOT_ALLOWED = 1003,   // HTTP 方法不允许
  NOT_FOUND = 1004,            // 资源未找到
  
  // 流相关错误 (2000-2999)
  STREAM_NOT_FOUND = 2000,     // 流不存在
  STREAM_ADD_FAILED = 2001,    // 添加流失败
  STREAM_REMOVE_FAILED = 2002, // 删除流失败
  STREAM_URL_INVALID = 2003,   // 流 URL 无效
  
  // WebRTC 相关错误 (3000-3999)
  WEBRTC_OFFER_INVALID = 3000, // SDP Offer 无效
  WEBRTC_TRANSPORT_FAILED = 3001, // WebRTC 传输创建失败
  WEBRTC_START_FAILED = 3002,  // WebRTC 启动失败
  WEBRTC_ANSWER_FAILED = 3003, // 生成 SDP Answer 失败
  
  // 服务器内部错误 (5000-5999)
  INTERNAL_ERROR = 5000,       // 服务器内部错误
  RESOURCE_EXHAUSTED = 5001,   // 资源耗尽
};

// 获取错误码对应的错误消息
inline std::string GetErrorMessage(ErrorCode code) {
  switch (code) {
    case ErrorCode::SUCCESS:
      return "Success";
    case ErrorCode::INVALID_REQUEST:
      return "Invalid request";
    case ErrorCode::INVALID_PARAMETER:
      return "Invalid parameter";
    case ErrorCode::JSON_PARSE_ERROR:
      return "JSON parse error";
    case ErrorCode::METHOD_NOT_ALLOWED:
      return "Method not allowed";
    case ErrorCode::NOT_FOUND:
      return "Resource not found";
    case ErrorCode::STREAM_NOT_FOUND:
      return "Stream not found";
    case ErrorCode::STREAM_ADD_FAILED:
      return "Failed to add stream";
    case ErrorCode::STREAM_REMOVE_FAILED:
      return "Failed to remove stream";
    case ErrorCode::STREAM_URL_INVALID:
      return "Invalid stream URL";
    case ErrorCode::WEBRTC_OFFER_INVALID:
      return "Invalid WebRTC offer";
    case ErrorCode::WEBRTC_TRANSPORT_FAILED:
      return "WebRTC transport creation failed";
    case ErrorCode::WEBRTC_START_FAILED:
      return "WebRTC transport start failed";
    case ErrorCode::WEBRTC_ANSWER_FAILED:
      return "Failed to generate WebRTC answer";
    case ErrorCode::INTERNAL_ERROR:
      return "Internal server error";
    case ErrorCode::RESOURCE_EXHAUSTED:
      return "Resource exhausted";
    default:
      return "Unknown error";
  }
}

}  // namespace webrtc_server

