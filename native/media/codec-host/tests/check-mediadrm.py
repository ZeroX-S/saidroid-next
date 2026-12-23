#!/usr/bin/env python3
"""Verify Widevine L3 + ClearKey MediaDrm / MediaCrypto native host contracts."""
import os
from pathlib import Path
import subprocess
import tempfile

HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

struct SdAMediaDrmByteArray {
  const uint8_t *data;
  size_t length;
};

struct SdAMediaDrmKeyValue {
  const char *mKey;
  const char *mValue;
};

extern "C" {
bool sd_AMediaCrypto_isCryptoSchemeSupported(const uint8_t *uuid);
bool sd_AMediaCrypto_requiresSecureDecoderComponent(const char *mime);
void *sd_AMediaCrypto_new(const uint8_t *uuid, const void *initData, size_t initDataSize);
void sd_AMediaCrypto_delete(void *crypto);
bool sd_AMediaDrm_isCryptoSchemeSupported(const uint8_t *uuid, const char *mimeType);
void *sd_AMediaDrm_createByUUID(const uint8_t *uuid);
void sd_AMediaDrm_release(void *drm);
int32_t sd_AMediaDrm_openSession(void *drm, SdAMediaDrmByteArray *id);
int32_t sd_AMediaDrm_closeSession(void *drm, const SdAMediaDrmByteArray *id);
int32_t sd_AMediaDrm_getKeyRequest(void *drm, const SdAMediaDrmByteArray *scope,
                                   const uint8_t *init, size_t initSize,
                                   const char *mimeType, int keyType,
                                   const SdAMediaDrmKeyValue *optionalParameters,
                                   size_t numOptionalParameters,
                                   const uint8_t **keyRequest, size_t *keyRequestSize);
int32_t sd_AMediaDrm_provideKeyResponse(void *drm, const SdAMediaDrmByteArray *scope,
                                        const uint8_t *response, size_t responseSize,
                                        SdAMediaDrmByteArray *keySetId);
int32_t sd_AMediaDrm_getPropertyString(void *drm, const char *propertyName,
                                       const char **propertyValue);
int32_t sd_AMediaDrm_getPropertyByteArray(void *drm, const char *propertyName,
                                          SdAMediaDrmByteArray *propertyValue);
int32_t sd_AMediaDrm_encrypt(void *drm, const SdAMediaDrmByteArray *sessionId,
                             const char *cipherAlgorithm, uint8_t *keyId, uint8_t *iv,
                             const uint8_t *input, uint8_t *output, size_t dataSize);
int32_t sd_AMediaDrm_decrypt(void *drm, const SdAMediaDrmByteArray *sessionId,
                             const char *cipherAlgorithm, uint8_t *keyId, uint8_t *iv,
                             const uint8_t *input, uint8_t *output, size_t dataSize);
int32_t sd_AMediaDrm_sign(void *drm, const SdAMediaDrmByteArray *sessionId,
                          const char *macAlgorithm, uint8_t *keyId,
                          const uint8_t *message, size_t messageSize,
                          uint8_t *signature, size_t *signatureSize);
int32_t sd_AMediaDrm_verify(void *drm, const SdAMediaDrmByteArray *sessionId,
                            const char *macAlgorithm, uint8_t *keyId,
                            const uint8_t *message, size_t messageSize,
                            const uint8_t *signature, size_t signatureSize);
}

int main() {
  static const uint8_t kWidevine[16] = {
      0xed, 0xef, 0x8b, 0xa9, 0x79, 0xd6, 0x4a, 0xce,
      0xa3, 0xc8, 0x27, 0xdc, 0xd5, 0x1d, 0x21, 0xed,
  };
  static const uint8_t kClearKey[16] = {
      0xe2, 0x71, 0x9d, 0x58, 0xa9, 0x85, 0xb3, 0xc9,
      0x78, 0x1a, 0xb0, 0x30, 0xaf, 0x78, 0xd3, 0x0e,
  };
  static const uint8_t kPlayReady[16] = {
      0x9a, 0x04, 0xf0, 0x79, 0x98, 0x40, 0x42, 0x86,
      0xab, 0x92, 0xe6, 0x5b, 0xe0, 0x88, 0x5f, 0x95,
  };

  assert(sd_AMediaDrm_isCryptoSchemeSupported(kWidevine, "video/mp4"));
  assert(sd_AMediaDrm_isCryptoSchemeSupported(kClearKey, "video/mp4"));
  assert(!sd_AMediaDrm_isCryptoSchemeSupported(kPlayReady, "video/mp4"));
  assert(sd_AMediaCrypto_isCryptoSchemeSupported(kWidevine));
  assert(!sd_AMediaCrypto_isCryptoSchemeSupported(kPlayReady));
  assert(!sd_AMediaCrypto_requiresSecureDecoderComponent("video/avc"));

  // Unsupported scheme creation returns nullptr
  assert(sd_AMediaDrm_createByUUID(kPlayReady) == nullptr);
  assert(sd_AMediaCrypto_new(kPlayReady, nullptr, 0) == nullptr);

  // Widevine L3 properties & deterministic deviceUniqueId scoped per package
  setenv("SAILDROID_PACKAGE", "com.example.alpha", 1);
  void *wv1 = sd_AMediaDrm_createByUUID(kWidevine);
  assert(wv1 != nullptr);
  const char *val = nullptr;
  assert(sd_AMediaDrm_getPropertyString(wv1, "securityLevel", &val) == 0 && strcmp(val, "L3") == 0);
  assert(sd_AMediaDrm_getPropertyString(wv1, "vendor", &val) == 0 && strcmp(val, "Google") == 0);
  assert(sd_AMediaDrm_getPropertyString(wv1, "hdcpLevel", &val) == 0 && strcmp(val, "HDCP-None") == 0);
  SdAMediaDrmByteArray uid1{};
  assert(sd_AMediaDrm_getPropertyByteArray(wv1, "deviceUniqueId", &uid1) == 0 && uid1.length == 32);
  std::string uid1_copy(reinterpret_cast<const char *>(uid1.data), uid1.length);

  setenv("SAILDROID_PACKAGE", "com.example.beta", 1);
  void *wv2 = sd_AMediaDrm_createByUUID(kWidevine);
  assert(wv2 != nullptr);
  SdAMediaDrmByteArray uid2{};
  assert(sd_AMediaDrm_getPropertyByteArray(wv2, "deviceUniqueId", &uid2) == 0 && uid2.length == 32);
  std::string uid2_copy(reinterpret_cast<const char *>(uid2.data), uid2.length);
  assert(uid1_copy != uid2_copy);

  // Open session + MediaCrypto + AES-CBC + HMAC-SHA256 roundtrip
  SdAMediaDrmByteArray sid{};
  assert(sd_AMediaDrm_openSession(wv1, &sid) == 0 && sid.length > 0);
  void *mc = sd_AMediaCrypto_new(kWidevine, sid.data, sid.length);
  assert(mc != nullptr);
  sd_AMediaCrypto_delete(mc);

  uint8_t kid[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
  uint8_t iv[16] = {16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1};
  const uint8_t plain[32] = "SailDroid-Widevine-L3-AES-CBC!!";
  uint8_t ct[32] = {0};
  uint8_t dec[32] = {0};
  assert(sd_AMediaDrm_encrypt(wv1, &sid, "AES/CBC/NoPadding", kid, iv, plain, ct, 32) == 0);
  assert(memcmp(plain, ct, 32) != 0);
  assert(sd_AMediaDrm_decrypt(wv1, &sid, "AES/CBC/NoPadding", kid, iv, ct, dec, 32) == 0);
  assert(memcmp(plain, dec, 32) == 0);

  uint8_t sig[32] = {0};
  size_t sig_len = sizeof(sig);
  assert(sd_AMediaDrm_sign(wv1, &sid, "HmacSHA256", kid, plain, 32, sig, &sig_len) == 0 && sig_len == 32);
  assert(sd_AMediaDrm_verify(wv1, &sid, "HmacSHA256", kid, plain, 32, sig, sig_len) == 0);
  sig[0] ^= 0xff;
  assert(sd_AMediaDrm_verify(wv1, &sid, "HmacSHA256", kid, plain, 32, sig, sig_len) != 0);
  assert(sd_AMediaDrm_closeSession(wv1, &sid) == 0);
  sd_AMediaDrm_release(wv1);
  sd_AMediaDrm_release(wv2);

  // ClearKey key request + JWK response roundtrip
  void *ck = sd_AMediaDrm_createByUUID(kClearKey);
  assert(ck != nullptr);
  SdAMediaDrmByteArray cksid{};
  assert(sd_AMediaDrm_openSession(ck, &cksid) == 0);
  const uint8_t *kreq = nullptr;
  size_t kreq_sz = 0;
  assert(sd_AMediaDrm_getKeyRequest(ck, &cksid, kid, 16, "video/mp4", 0, nullptr, 0, &kreq, &kreq_sz) == 0);
  std::string kreq_s(reinterpret_cast<const char *>(kreq), kreq_sz);
  assert(kreq_s.find("\"kids\":") != std::string::npos);
  const char *jwk = "{\"keys\":[{\"kty\":\"oct\",\"k\":\"AQIDBAUGBwgJCgsMDQ4PEA\",\"kid\":\"AQIDBAUGBwgJCgsMDQ4PEA\"}]}";
  SdAMediaDrmByteArray ksid{};
  assert(sd_AMediaDrm_provideKeyResponse(ck, &cksid, reinterpret_cast<const uint8_t *>(jwk), strlen(jwk), &ksid) == 0);
  assert(ksid.length > 0);
  assert(sd_AMediaDrm_closeSession(ck, &cksid) == 0);
  sd_AMediaDrm_release(ck);

  printf("MEDIADRM_CONTRACT=PASS|widevine_l3=ok|clearkey=ok|uid_isolated=ok|crypto_ops=ok\n");
  return 0;
}
'''


def main() -> None:
    repo = Path(__file__).resolve().parents[4]
    jni_inc = os.environ.get('JAVA_HOME', '/usr/lib/jvm/default-java') + '/include'
    if not Path(jni_inc, 'jni.h').is_file():
        for cand in sorted(Path('/usr/lib/jvm').glob('*/include')):
            if (cand / 'jni.h').is_file():
                jni_inc = str(cand)
                break
    cflags = subprocess.check_output(['pkg-config', '--cflags', 'libcrypto'], text=True).split()
    libs = subprocess.check_output(['pkg-config', '--libs', 'libcrypto'], text=True).split()
    with tempfile.TemporaryDirectory(prefix='sd-mediadrm-') as tmp:
        work = Path(tmp)
        harness = work / 'harness.cpp'
        harness.write_text(HARNESS, encoding='utf-8')
        exe = work / 'mediadrm_probe'
        subprocess.run([
            'g++', '-std=c++17', '-O2', '-Wall', '-Wextra',
            '-I', jni_inc, '-I', jni_inc + '/linux',
            *cflags,
            str(repo / 'native/media/codec-host/mediadrm-host.cpp'),
            str(harness),
            '-o', str(exe),
            *libs, '-lpthread',
        ], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
