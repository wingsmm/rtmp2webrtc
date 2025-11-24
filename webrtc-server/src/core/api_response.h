#pragma once

#include "error_code.h"
#include <nlohmann/json.hpp>

namespace webrtc_server {

// 创建成功响应
inline nlohmann::json CreateSuccessResponse(const nlohmann::json& data = {}) {
  nlohmann::json response;
  response["error"] = false;
  response["code"] = static_cast<int>(ErrorCode::SUCCESS);
  response["message"] = GetErrorMessage(ErrorCode::SUCCESS);
  if (!data.empty()) {
    response["data"] = data;
  }
  return response;
}

// 创建错误响应
inline nlohmann::json CreateErrorResponse(ErrorCode code, const std::string& detail = "") {
  nlohmann::json response;
  response["error"] = true;
  response["code"] = static_cast<int>(code);
  response["message"] = GetErrorMessage(code);
  if (!detail.empty()) {
    response["detail"] = detail;
  }
  return response;
}

}  // namespace webrtc_server

