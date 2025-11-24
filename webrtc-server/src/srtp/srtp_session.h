#pragma once

#include <srtp2/srtp.h>

#include <map>
#include <string>

#include "spdlog/spdlog.h"

// LibSrtpInitializer 类，用于初始化 libSRTP 库  
class LibSrtpInitializer {  
 public:  
  // 获取类的单例引用  
  static LibSrtpInitializer& GetInstance() {  
    static LibSrtpInitializer instance;  
    return instance;  
  }  
  
  // 初始化 libSRTP 库  
  bool Initialize() {  
    int err = srtp_init();  // 调用 libSRTP 的初始化函数  
    return err == srtp_err_status_ok;  // 如果返回值为 srtp_err_status_ok，则表示初始化成功  
  }  
  
 private:  
  // 私有构造函数，确保单例模式  
  LibSrtpInitializer() = default;  
  
  // 析构函数，在程序结束时调用 libSRTP 的关闭函数  
  ~LibSrtpInitializer() {  
    int err = srtp_shutdown();  // 调用 libSRTP 的关闭函数  
    if (err != srtp_err_status_ok)  // 如果关闭失败，则记录错误日志  
      spdlog::error("srtp_shutdown failed. err = {}.", err);  
  }  
};  
  
// SrtpSession 类，用于管理 SRTP 会话  
class SrtpSession {  
 public:  
  // 枚举类型，表示不同的加密套件  
  enum class CipherSuite {  
    SUITE_NONE,               // 无加密  
    SUITE_AES_CM_128_HMAC_SHA1_80,  // AES-CM-128 with HMAC-SHA1 (80-bit auth tag)  
    SUITE_AES_CM_128_HMAC_SHA1_32,  // AES-CM-128 with HMAC-SHA1 (32-bit auth tag)  
    SUITE_AEAD_AES_128_GCM,   // AES-128 GCM (Galois/Counter Mode)  
    SUITE_AEAD_AES_256_GCM    // AES-256 GCM  
  };  
  
  // 结构体，用于存储加密套件的密钥和盐的长度  
  struct CipherSuiteKeySaltLength {  
    CipherSuiteKeySaltLength() = default;  
    CipherSuiteKeySaltLength(size_t key_length, size_t salt_length)  
        : key_length_{key_length}, salt_length_{salt_length} {}  
    size_t key_length_{0};  // 密钥长度  
    size_t salt_length_{0};  // 盐长度  
  };  
  
  // 将字符串转换为加密套件  
  static SrtpSession::CipherSuite GetCipherSuiteFromString(const std::string& str);  
  
  // 获取加密套件的密钥和盐长度  
  static SrtpSession::CipherSuiteKeySaltLength GetSuiteKeySaltLength(SrtpSession::CipherSuite suite);  
  
  // 构造函数和析构函数  
  SrtpSession();  
  ~SrtpSession();  
  
  // 初始化 SRTP 会话  
  bool Init(bool is_incoming, CipherSuite suite, uint8_t* key, size_t keyLen);  
  
  // 加密/签名 RTP/RTCP 数据包（就地操作）  
  // 如果使用 HMAC，数据包大小会增加  
  bool ProtectRtp(void* data, int in_len, int max_len, int* out_len);  
  bool ProtectRtcp(void* data, int in_len, int max_len, int* out_len);  
  
  // 解密/验证 RTP/RTCP 数据包  
  // 如果使用 HMAC，数据包大小会减少  
  bool UnprotectRtp(void* data, int in_len, int* out_len);  
  bool UnprotectRtcp(void* data, int in_len, int* out_len);  
  
 private:  
  // 静态成员变量，用于字符串和加密套件之间的转换，以及存储加密套件的密钥和盐长度  
  static std::map<std::string, SrtpSession::CipherSuite> str_to_cipher_suite_;  
  static std::map<SrtpSession::CipherSuite, CipherSuiteKeySaltLength> cipher_suites_key_salt_length_;  
  
  // SRTP 会话上下文  
  srtp_ctx_t_* session_{nullptr};  
  
  // RTP 和 RTCP 认证标签长度  
  int rtp_auth_tag_len_{0};  
  int rtcp_auth_tag_len_{0};  
};