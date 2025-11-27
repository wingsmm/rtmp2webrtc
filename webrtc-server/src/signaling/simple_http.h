#pragma once

#include <asio.hpp>
#include <string>
#include <string_view>
#include <unordered_map>
#include <sstream>
#include <algorithm>
#include <cctype>

namespace simple_http {

enum class Method {
  GET,
  POST,
  DELETE,
  OPTIONS,
  UNKNOWN
};

struct Request {
  Method method = Method::UNKNOWN;
  std::string target;
  std::string version = "HTTP/1.1";
  std::unordered_map<std::string, std::string> headers;
  std::string body;
  bool keep_alive = false;

  Method GetMethod() const { return method; }
  std::string_view GetTarget() const { return target; }
  std::string_view GetBody() const { return body; }
  bool KeepAlive() const { return keep_alive; }
  
  // Helper to check if target starts with prefix
  bool TargetStartsWith(const std::string& prefix) const {
    return target.size() >= prefix.size() && 
           target.substr(0, prefix.size()) == prefix;
  }
};

struct Response {
  int status_code = 200;
  std::string status_text = "OK";
  std::unordered_map<std::string, std::string> headers;
  std::string body;
  bool need_eof = false;

  void SetHeader(const std::string& name, const std::string& value) {
    headers[name] = value;
  }

  void SetBody(const std::string& content) {
    body = content;
    SetHeader("Content-Length", std::to_string(content.size()));
  }

  bool NeedEof() const { return need_eof; }
};

class Parser {
 public:
  static bool ParseRequest(const std::string& raw, Request& req) {
    if (raw.empty()) return false;
    
    std::istringstream iss(raw);
    std::string line;

    // Parse request line
    if (!std::getline(iss, line)) return false;
    
    // Remove \r if present
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    
    std::istringstream req_line(line);
    std::string method_str, target, version;
    req_line >> method_str >> target >> version;

    // Convert method string to enum
    if (method_str == "GET") req.method = Method::GET;
    else if (method_str == "POST") req.method = Method::POST;
    else if (method_str == "DELETE") req.method = Method::DELETE;
    else if (method_str == "OPTIONS") req.method = Method::OPTIONS;
    else req.method = Method::UNKNOWN;

    req.target = target;
    if (!version.empty()) {
      // Remove \r if present
      if (version.back() == '\r') version.pop_back();
      req.version = version;
    }

    // Parse headers
    while (std::getline(iss, line)) {
      // Remove \r if present
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      
      // Empty line indicates end of headers
      if (line.empty()) break;
      
      auto pos = line.find(':');
      if (pos != std::string::npos) {
        std::string key = line.substr(0, pos);
        std::string value = line.substr(pos + 1);
        
        // Trim whitespace from key
        while (!key.empty() && std::isspace(key.back())) key.pop_back();
        
        // Trim whitespace from value
        while (!value.empty() && std::isspace(value[0])) {
          value.erase(0, 1);
        }
        while (!value.empty() && std::isspace(value.back())) {
          value.pop_back();
        }
        
        // Case-insensitive header key comparison
        std::string key_lower = key;
        std::transform(key_lower.begin(), key_lower.end(), key_lower.begin(), ::tolower);
        
        req.headers[key_lower] = value;
        if (key_lower == "connection" && value == "keep-alive") {
          req.keep_alive = true;
        }
      }
    }

    // Parse body (everything after empty line)
    std::ostringstream body_stream;
    while (std::getline(iss, line)) {
      body_stream << line;
      if (!iss.eof()) body_stream << "\n";
    }
    req.body = body_stream.str();
    // Remove trailing \r if present
    if (!req.body.empty() && req.body.back() == '\r') {
      req.body.pop_back();
    }

    return true;
  }

  static std::string SerializeResponse(const Response& resp) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << resp.status_code << " " << resp.status_text << "\r\n";

    for (const auto& [key, value] : resp.headers) {
      oss << key << ": " << value << "\r\n";
    }

    oss << "\r\n";
    oss << resp.body;

    return oss.str();
  }
};

}  // namespace simple_http

