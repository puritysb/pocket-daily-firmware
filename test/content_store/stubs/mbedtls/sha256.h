#pragma once
#include <cstddef>
#include <cstdint>
namespace FakeSha256 {
inline size_t bytesHashed = 0;
}
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
using mbedtls_sha256_context = CC_SHA256_CTX;
inline int mbedtls_sha256_starts(mbedtls_sha256_context* ctx, int) { return CC_SHA256_Init(ctx) == 1 ? 0 : -1; }
inline int mbedtls_sha256_update(mbedtls_sha256_context* ctx, const uint8_t* data, size_t size) {
  FakeSha256::bytesHashed += size;
  return CC_SHA256_Update(ctx, data, static_cast<CC_LONG>(size)) == 1 ? 0 : -1;
}
inline int mbedtls_sha256_finish(mbedtls_sha256_context* ctx, uint8_t* out) {
  return CC_SHA256_Final(out, ctx) == 1 ? 0 : -1;
}
inline void mbedtls_sha256_init(mbedtls_sha256_context*) {}
inline void mbedtls_sha256_free(mbedtls_sha256_context*) {}
#else
#include <openssl/evp.h>
using mbedtls_sha256_context = EVP_MD_CTX*;
inline void mbedtls_sha256_init(mbedtls_sha256_context* ctx) { *ctx = EVP_MD_CTX_new(); }
inline void mbedtls_sha256_free(mbedtls_sha256_context* ctx) {
  EVP_MD_CTX_free(*ctx);
  *ctx = nullptr;
}
inline int mbedtls_sha256_starts(mbedtls_sha256_context* ctx, int) {
  return *ctx && EVP_DigestInit_ex(*ctx, EVP_sha256(), nullptr) == 1 ? 0 : -1;
}
inline int mbedtls_sha256_update(mbedtls_sha256_context* ctx, const uint8_t* data, size_t size) {
  FakeSha256::bytesHashed += size;
  return *ctx && EVP_DigestUpdate(*ctx, data, size) == 1 ? 0 : -1;
}
inline int mbedtls_sha256_finish(mbedtls_sha256_context* ctx, uint8_t* out) {
  return *ctx && EVP_DigestFinal_ex(*ctx, out, nullptr) == 1 ? 0 : -1;
}
#endif
