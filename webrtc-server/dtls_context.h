#pragma once

#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/tls1.h>
#include <openssl/x509v3.h>

#include <cstdint>
#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "random.h"

class DtlsContext {  
 public:  
  // 枚举类型，表示不同的哈希算法  
  enum Hash { kSha1, kSha224, kSha256, kSha384, kSha512, kUnknown };  
  
  // 析构函数  
  ~DtlsContext();  
  
  // 获取类的单例引用  
  static DtlsContext& GetInstance();  
  
  // 初始化DtlsContext  
  bool Initialize();  
  
  // 获取DTLS上下文（SSL_CTX）  
  SSL_CTX* GetDtlsContext() const;  
  
  // 获取证书的指纹（根据指定的哈希算法）  
  std::string GetCertificateFingerPrint(Hash hash);  
  
  // 将哈希算法名称转换为枚举值  
  static DtlsContext::Hash GetHashFromString(const std::string& hash_name);  
  
  // 将枚举值转换为哈希算法名称  
  static std::string GetStringFromHash(DtlsContext::Hash hash);  
  
  // 判断数据是否为DTLS数据包  
  static bool IsDtls(uint8_t* data, size_t size);  
  
 private:  
  // 使用类型定义简化代码  
  using LocalFingerPrints = std::map<Hash, std::string>;  
  using AvailableHashes = std::vector<Hash>;  
  
  // 私有构造函数，确保单例模式  
  DtlsContext() = default;  
  
  // 生成RSA密钥对  
  bool MakeRSAKeyPair();  
  
  // 生成证书  
  bool MakeCertificate();  
  
  // 释放资源  
  void ReleaseResources();  
  
  // DTLS上下文（SSL_CTX），用于DTLS连接  
  SSL_CTX* ssl_ctx_{nullptr};  
  
  // 证书对象  
  X509* certificate_{nullptr};  
  
  // 私钥对象  
  EVP_PKEY* private_key_{nullptr};  
  
  // 存储本地证书的指纹（根据不同的哈希算法）  
  LocalFingerPrints localFingerPrints_;  
  
  // 可用的哈希算法列表  
  AvailableHashes availableHashes_;  
  
  // 随机数生成器  
  Random random_;  
  
  // 静态成员变量，用于哈希算法名称和枚举值之间的转换  
  static std::map<std::string, DtlsContext::Hash> string_to_Hash_;  
  static std::map<DtlsContext::Hash, std::string> Hash_tp_string_;  
};