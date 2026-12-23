#include <jni.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

// Supported DRM Scheme UUIDs (big-endian 16-byte wire representation):
// 1. Widevine: edef8ba9-79d6-4ace-a3c8-27dcd51d21ed
static const uint8_t kUuidWidevine[16] = {
    0xed, 0xef, 0x8b, 0xa9, 0x79, 0xd6, 0x4a, 0xce,
    0xa3, 0xc8, 0x27, 0xdc, 0xd5, 0x1d, 0x21, 0xed,
};
// 2. W3C Common PSSH / ClearKey: 1077efec-c0b2-4d02-ace3-3c1e52e2fb4b
static const uint8_t kUuidClearKeyW3c[16] = {
    0x10, 0x77, 0xef, 0xec, 0xc0, 0xb2, 0x4d, 0x02,
    0xac, 0xe3, 0x3c, 0x1e, 0x52, 0xe2, 0xfb, 0x4b,
};
// 3. DASH-IF ClearKey: e2719d58-a985-b3c9-781a-b030af78d30e
static const uint8_t kUuidClearKeyDash[16] = {
    0xe2, 0x71, 0x9d, 0x58, 0xa9, 0x85, 0xb3, 0xc9,
    0x78, 0x1a, 0xb0, 0x30, 0xaf, 0x78, 0xd3, 0x0e,
};

enum class DrmScheme {
  Unsupported = 0,
  Widevine = 1,
  ClearKey = 2,
};

static DrmScheme classify_uuid(const uint8_t *uuid, size_t len) {
  if (!uuid || len != 16) return DrmScheme::Unsupported;
  if (memcmp(uuid, kUuidWidevine, 16) == 0) return DrmScheme::Widevine;
  if (memcmp(uuid, kUuidClearKeyW3c, 16) == 0) return DrmScheme::ClearKey;
  if (memcmp(uuid, kUuidClearKeyDash, 16) == 0) return DrmScheme::ClearKey;
  return DrmScheme::Unsupported;
}

// API 28 MediaDrm constants
constexpr int32_t kSecurityLevelSwSecureCrypto = 1;
constexpr int32_t kHdcpNone = 1;
constexpr int32_t kKeyRequestTypeInitial = 0;

// NDK media_status_t error codes
constexpr int32_t kAMediaOk = 0;
constexpr int32_t kAMediaErrorInvalidParameter = -10004;
constexpr int32_t kAMediaDrmSessionNotOpened = -20002;
constexpr int32_t kAMediaDrmUnsupportedScheme = -20009;

static std::string read_first_line(const char *path) {
  FILE *fp = fopen(path, "r");
  if (!fp) return {};
  char buf[128] = {0};
  std::string out;
  if (fgets(buf, sizeof(buf), fp)) {
    buf[strcspn(buf, "\r\n \t")] = '\0';
    out = buf;
  }
  fclose(fp);
  return out;
}

static std::vector<uint8_t> derive_device_unique_id(const std::string &pkg_override) {
  std::string seed = read_first_line("/home/art/data/settings/android-id");
  if (seed.empty()) seed = read_first_line("/etc/machine-id");
  if (seed.empty()) {
    const char *data_dir = getenv("SAILDROID_DATA_DIR");
    seed = (data_dir && *data_dir) ? data_dir : "saildroid-mediadrm-v1";
  }
  std::string pkg = pkg_override;
  if (pkg.empty()) {
    const char *env_pkg = getenv("SAILDROID_PACKAGE");
    pkg = (env_pkg && *env_pkg) ? env_pkg : "android";
  }
  std::string msg = "saildroid-widevine-l3:" + pkg;
  uint8_t mac[32] = {0};
  unsigned int mac_len = 0;
  if (!HMAC(EVP_sha256(), seed.data(), static_cast<int>(seed.size()),
            reinterpret_cast<const unsigned char *>(msg.data()), msg.size(),
            mac, &mac_len) ||
      mac_len != 32) {
    SHA256(reinterpret_cast<const unsigned char *>(msg.data()), msg.size(), mac);
  }
  return std::vector<uint8_t>(mac, mac + 32);
}

static std::string base64url_encode(const uint8_t *data, size_t len) {
  static const char kTbl[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = static_cast<uint32_t>(data[i]) << 16;
    if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
    if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
    out.push_back(kTbl[(v >> 18) & 0x3f]);
    out.push_back(kTbl[(v >> 12) & 0x3f]);
    if (i + 1 < len) out.push_back(kTbl[(v >> 6) & 0x3f]);
    if (i + 2 < len) out.push_back(kTbl[v & 0x3f]);
  }
  return out;
}

static bool base64url_decode(const std::string &in, std::vector<uint8_t> &out) {
  out.clear();
  uint32_t acc = 0;
  int bits = 0;
  for (char ch : in) {
    if (ch == '=') break;
    int v = -1;
    if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
    else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
    else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
    else if (ch == '-' || ch == '+') v = 62;
    else if (ch == '_' || ch == '/') v = 63;
    else continue;
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<uint8_t>((acc >> bits) & 0xff));
    }
  }
  return !out.empty();
}

static std::string build_clearkey_request(const uint8_t *init, size_t init_sz) {
  std::vector<std::string> kids;
  // Parse ISO BMFF PSSH v1 box if present (magic 'pssh' at offset 4, version=1 at offset 8).
  if (init && init_sz >= 32 && memcmp(init + 4, "pssh", 4) == 0 && init[8] == 1) {
    uint32_t count = (static_cast<uint32_t>(init[28]) << 24) |
                     (static_cast<uint32_t>(init[29]) << 16) |
                     (static_cast<uint32_t>(init[30]) << 8) |
                     static_cast<uint32_t>(init[31]);
    size_t pos = 32;
    for (uint32_t i = 0; i < count && pos + 16 <= init_sz && i < 64; ++i) {
      kids.push_back(base64url_encode(init + pos, 16));
      pos += 16;
    }
  } else if (init && init_sz > 0 && init[0] == '{') {
    return std::string(reinterpret_cast<const char *>(init), init_sz);
  } else if (init && init_sz >= 16 && (init_sz % 16) == 0) {
    for (size_t pos = 0; pos + 16 <= init_sz && kids.size() < 64; pos += 16) {
      kids.push_back(base64url_encode(init + pos, 16));
    }
  }
  std::string json = "{\"kids\":[";
  for (size_t i = 0; i < kids.size(); ++i) {
    if (i > 0) json += ",";
    json += "\"" + kids[i] + "\"";
  }
  json += "],\"type\":\"temporary\"}";
  return json;
}

static void parse_clearkey_jwk_response(const uint8_t *resp, size_t resp_sz,
                                        std::map<std::vector<uint8_t>, std::vector<uint8_t>> &keys) {
  if (!resp || resp_sz == 0) return;
  std::string s(reinterpret_cast<const char *>(resp), resp_sz);
  auto extract_field = [&](size_t from, const char *key, std::string &val, size_t &after) -> bool {
    std::string needle = std::string("\"") + key + "\"";
    size_t kp = s.find(needle, from);
    if (kp == std::string::npos) return false;
    size_t col = s.find(':', kp + needle.size());
    if (col == std::string::npos) return false;
    size_t q1 = s.find('"', col + 1);
    if (q1 == std::string::npos) return false;
    size_t q2 = s.find('"', q1 + 1);
    if (q2 == std::string::npos) return false;
    val = s.substr(q1 + 1, q2 - q1 - 1);
    after = q2 + 1;
    return true;
  };
  size_t pos = 0;
  while (pos < s.size()) {
    size_t obj = s.find('{', pos);
    if (obj == std::string::npos) break;
    size_t end = s.find('}', obj);
    if (end == std::string::npos) break;
    std::string k_b64, kid_b64;
    size_t dummy1 = 0, dummy2 = 0;
    if (extract_field(obj, "k", k_b64, dummy1) && dummy1 <= end &&
        extract_field(obj, "kid", kid_b64, dummy2) && dummy2 <= end) {
      std::vector<uint8_t> kid_bytes, k_bytes;
      if (base64url_decode(kid_b64, kid_bytes) && base64url_decode(k_b64, k_bytes)) {
        keys[kid_bytes] = k_bytes;
      }
    }
    pos = end + 1;
  }
}

struct DrmSession {
  std::string id;
  int32_t security_level = kSecurityLevelSwSecureCrypto;
  std::string cipher_algo = "AES/CBC/NoPadding";
  std::string mac_algo = "HmacSHA256";
  std::map<std::vector<uint8_t>, std::vector<uint8_t>> keys;
};

struct SdMediaDrmInstance {
  std::mutex mu;
  DrmScheme scheme = DrmScheme::Widevine;
  std::string pkg_name;
  std::map<std::string, std::string> str_props;
  std::map<std::string, std::vector<uint8_t>> byte_props;
  std::map<std::string, DrmSession> sessions;
  uint64_t next_session_seq = 1;
  jobject weak_java_self = nullptr;
  void *ndk_event_listener = nullptr;

  // Scratch buffers keeping NDK const char* / const uint8_t* return pointers alive
  std::string last_ndk_str;
  std::vector<uint8_t> last_ndk_bytes;
  std::string last_ndk_session_id;
  std::vector<uint8_t> last_ndk_key_req;
  std::vector<uint8_t> last_ndk_prov_req;
  std::string last_ndk_prov_url;
  std::string last_ndk_keyset_id;

  explicit SdMediaDrmInstance(DrmScheme sc, const std::string &pkg)
      : scheme(sc), pkg_name(pkg) {
    byte_props["deviceUniqueId"] = derive_device_unique_id(pkg);
    byte_props["provisioningUniqueId"] = derive_device_unique_id(pkg + ":prov");
    byte_props["serviceCertificate"] = {};
    byte_props["metrics"] = {};
    if (sc == DrmScheme::Widevine) {
      str_props["vendor"] = "Google";
      str_props["version"] = "14.0.0";
      str_props["description"] = "Widevine CDM";
      str_props["algorithms"] = "AES/CBC/NoPadding,HmacSHA256";
      str_props["securityLevel"] = "L3";
      str_props["systemId"] = "4445";
      str_props["hdcpLevel"] = "HDCP-None";
      str_props["maxHdcpLevel"] = "HDCP-None";
      str_props["usageReportingSupport"] = "false";
      str_props["maxNumberOfSessions"] = "16";
      str_props["appId"] = pkg;
      str_props["privacyMode"] = "disable";
      str_props["sessionSharing"] = "disable";
    } else {
      str_props["vendor"] = "Google";
      str_props["version"] = "1.2";
      str_props["description"] = "ClearKey CDM";
      str_props["algorithms"] = "";
      str_props["listenerTestSupport"] = "true";
    }
  }

  std::string open_session_locked(int32_t level) {
    char buf[32];
    snprintf(buf, sizeof(buf), "sid%llu",
             static_cast<unsigned long long>(next_session_seq++));
    DrmSession sess;
    sess.id = buf;
    sess.security_level = (level > 0) ? level : kSecurityLevelSwSecureCrypto;
    sessions[sess.id] = std::move(sess);
    return buf;
  }

  std::vector<uint8_t> resolve_key_locked(const DrmSession &sess,
                                          const std::vector<uint8_t> &key_id,
                                          size_t want_len) const {
    auto it = sess.keys.find(key_id);
    if (it != sess.keys.end() && it->second.size() >= want_len) {
      return std::vector<uint8_t>(it->second.begin(),
                                  it->second.begin() + static_cast<ptrdiff_t>(want_len));
    }
    // Derive a deterministic session-scoped key from deviceUniqueId + key_id so generic
    // CryptoSession operations succeed cleanly when no offline license server was contacted.
    uint8_t digest[32] = {0};
    auto uid_it = byte_props.find("deviceUniqueId");
    const uint8_t *seed = (uid_it != byte_props.end() && !uid_it->second.empty())
                              ? uid_it->second.data()
                              : reinterpret_cast<const uint8_t *>("sd-drm-key");
    size_t seed_len = (uid_it != byte_props.end() && !uid_it->second.empty())
                          ? uid_it->second.size()
                          : 10;
    unsigned int out_len = 0;
    HMAC(EVP_sha256(), seed, static_cast<int>(seed_len),
         key_id.data(), key_id.size(), digest, &out_len);
    return std::vector<uint8_t>(digest, digest + std::min<size_t>(want_len, 32));
  }
};

struct SdMediaCryptoInstance {
  DrmScheme scheme = DrmScheme::Widevine;
  std::vector<uint8_t> session_id;
};

// JNI globals
static JavaVM *g_drm_jvm = nullptr;
static jfieldID g_drm_ctx_field = nullptr;
static jfieldID g_crypto_ctx_field = nullptr;

static void throw_jni(JNIEnv *e, const char *cls_name, const char *msg) {
  if (!e || e->ExceptionCheck()) return;
  jclass cls = e->FindClass(cls_name);
  if (cls) {
    e->ThrowNew(cls, msg ? msg : "");
    e->DeleteLocalRef(cls);
  }
}

static std::string jstr_utf(JNIEnv *e, jstring s) {
  if (!e || !s) return {};
  const char *p = e->GetStringUTFChars(s, nullptr);
  if (!p) return {};
  std::string out(p);
  e->ReleaseStringUTFChars(s, p);
  return out;
}

static std::vector<uint8_t> jba_to_vec(JNIEnv *e, jbyteArray arr) {
  if (!e || !arr) return {};
  jsize n = e->GetArrayLength(arr);
  if (n <= 0) return {};
  std::vector<uint8_t> out(static_cast<size_t>(n));
  e->GetByteArrayRegion(arr, 0, n, reinterpret_cast<jbyte *>(out.data()));
  return out;
}

static jbyteArray vec_to_jba(JNIEnv *e, const uint8_t *data, size_t len) {
  jbyteArray arr = e->NewByteArray(static_cast<jsize>(len));
  if (!arr) return nullptr;
  if (len > 0 && data) {
    e->SetByteArrayRegion(arr, 0, static_cast<jsize>(len),
                          reinterpret_cast<const jbyte *>(data));
  }
  return arr;
}

static SdMediaDrmInstance *get_drm(JNIEnv *e, jobject self) {
  if (!e || !self || !g_drm_ctx_field) return nullptr;
  return reinterpret_cast<SdMediaDrmInstance *>(
      static_cast<uintptr_t>(e->GetLongField(self, g_drm_ctx_field)));
}

static void set_drm(JNIEnv *e, jobject self, SdMediaDrmInstance *inst) {
  if (!e || !self || !g_drm_ctx_field) return;
  e->SetLongField(self, g_drm_ctx_field,
                  static_cast<jlong>(reinterpret_cast<uintptr_t>(inst)));
}

// ---- MediaDrm JNI methods ----
static void jni_drm_native_init(JNIEnv *, jclass) {}

static jboolean jni_drm_is_supported(JNIEnv *e, jclass, jbyteArray uuid_arr, jstring /*mime*/) {
  auto uuid = jba_to_vec(e, uuid_arr);
  return classify_uuid(uuid.data(), uuid.size()) != DrmScheme::Unsupported ? JNI_TRUE : JNI_FALSE;
}

static void jni_drm_native_setup(JNIEnv *e, jobject self, jobject weak_this,
                                 jbyteArray uuid_arr, jstring app_pkg) {
  auto uuid = jba_to_vec(e, uuid_arr);
  DrmScheme sc = classify_uuid(uuid.data(), uuid.size());
  if (sc == DrmScheme::Unsupported) {
    throw_jni(e, "android/media/UnsupportedSchemeException",
              "Unsupported DRM scheme UUID");
    return;
  }
  auto *inst = new SdMediaDrmInstance(sc, jstr_utf(e, app_pkg));
  if (weak_this) inst->weak_java_self = e->NewGlobalRef(weak_this);
  set_drm(e, self, inst);
}

static void jni_drm_native_release(JNIEnv *e, jobject self) {
  auto *inst = get_drm(e, self);
  set_drm(e, self, nullptr);
  if (inst) {
    if (inst->weak_java_self) {
      e->DeleteGlobalRef(inst->weak_java_self);
      inst->weak_java_self = nullptr;
    }
    delete inst;
  }
}

static jbyteArray jni_drm_open_session(JNIEnv *e, jobject self, jint level) {
  auto *inst = get_drm(e, self);
  if (!inst) {
    throw_jni(e, "java/lang/IllegalStateException", "MediaDrm released");
    return nullptr;
  }
  std::lock_guard<std::mutex> g(inst->mu);
  std::string sid = inst->open_session_locked(level);
  return vec_to_jba(e, reinterpret_cast<const uint8_t *>(sid.data()), sid.size());
}

static void jni_drm_close_session(JNIEnv *e, jobject self, jbyteArray sid_arr) {
  auto *inst = get_drm(e, self);
  if (!inst || !sid_arr) return;
  auto sid = jba_to_vec(e, sid_arr);
  std::string key(reinterpret_cast<const char *>(sid.data()), sid.size());
  std::lock_guard<std::mutex> g(inst->mu);
  inst->sessions.erase(key);
}

static jobject jni_drm_get_key_request(JNIEnv *e, jobject self, jbyteArray scope_arr,
                                       jbyteArray init_arr, jstring /*mime*/, jint /*key_type*/,
                                       jobject /*opt_params*/) {
  auto *inst = get_drm(e, self);
  if (!inst || !scope_arr) {
    throw_jni(e, "java/lang/IllegalArgumentException", "Invalid MediaDrm session");
    return nullptr;
  }
  auto init = jba_to_vec(e, init_arr);
  std::vector<uint8_t> payload;
  if (inst->scheme == DrmScheme::ClearKey) {
    std::string ck = build_clearkey_request(init.data(), init.size());
    payload.assign(ck.begin(), ck.end());
  } else {
    payload = init.empty() ? std::vector<uint8_t>{0x08, 0x01} : init;
  }
  jclass kr_cls = e->FindClass("android/media/MediaDrm$KeyRequest");
  if (!kr_cls) return nullptr;
  jmethodID ctor = e->GetMethodID(kr_cls, "<init>", "()V");
  jfieldID f_data = e->GetFieldID(kr_cls, "mData", "[B");
  jfieldID f_url = e->GetFieldID(kr_cls, "mDefaultUrl", "Ljava/lang/String;");
  jfieldID f_type = e->GetFieldID(kr_cls, "mRequestType", "I");
  jobject obj = ctor ? e->NewObject(kr_cls, ctor) : nullptr;
  if (obj) {
    jbyteArray jdata = vec_to_jba(e, payload.data(), payload.size());
    jstring jurl = e->NewStringUTF("");
    if (f_data && jdata) e->SetObjectField(obj, f_data, jdata);
    if (f_url && jurl) e->SetObjectField(obj, f_url, jurl);
    if (f_type) e->SetIntField(obj, f_type, kKeyRequestTypeInitial);
    if (jdata) e->DeleteLocalRef(jdata);
    if (jurl) e->DeleteLocalRef(jurl);
  }
  e->DeleteLocalRef(kr_cls);
  return obj;
}

static jbyteArray jni_drm_provide_key_response(JNIEnv *e, jobject self,
                                               jbyteArray scope_arr, jbyteArray resp_arr) {
  auto *inst = get_drm(e, self);
  if (!inst || !scope_arr || !resp_arr) {
    throw_jni(e, "java/lang/IllegalArgumentException", "Invalid key response");
    return nullptr;
  }
  auto scope = jba_to_vec(e, scope_arr);
  auto resp = jba_to_vec(e, resp_arr);
  std::string sid(reinterpret_cast<const char *>(scope.data()), scope.size());
  std::lock_guard<std::mutex> g(inst->mu);
  auto it = inst->sessions.find(sid);
  if (it != inst->sessions.end() && inst->scheme == DrmScheme::ClearKey) {
    parse_clearkey_jwk_response(resp.data(), resp.size(), it->second.keys);
  }
  const char *ksid = "ksid-1";
  return vec_to_jba(e, reinterpret_cast<const uint8_t *>(ksid), strlen(ksid));
}

static void jni_drm_restore_keys(JNIEnv *, jobject, jbyteArray, jbyteArray) {}

static void jni_drm_remove_keys(JNIEnv *e, jobject self, jbyteArray sid_arr) {
  auto *inst = get_drm(e, self);
  if (!inst || !sid_arr) return;
  auto sid = jba_to_vec(e, sid_arr);
  std::string key(reinterpret_cast<const char *>(sid.data()), sid.size());
  std::lock_guard<std::mutex> g(inst->mu);
  auto it = inst->sessions.find(key);
  if (it != inst->sessions.end()) it->second.keys.clear();
}

static jobject jni_drm_query_key_status(JNIEnv *e, jobject self, jbyteArray /*sid_arr*/) {
  (void)self;
  jclass cls = e->FindClass("java/util/HashMap");
  if (!cls) return nullptr;
  jmethodID ctor = e->GetMethodID(cls, "<init>", "()V");
  jmethodID put = e->GetMethodID(cls, "put",
                                 "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
  jobject map = ctor ? e->NewObject(cls, ctor) : nullptr;
  if (map && put) {
    jstring k1 = e->NewStringUTF("LicenseType");
    jstring v1 = e->NewStringUTF("Streaming");
    jstring k2 = e->NewStringUTF("PersistAllowed");
    jstring v2 = e->NewStringUTF("False");
    jobject p1 = e->CallObjectMethod(map, put, k1, v1);
    jobject p2 = e->CallObjectMethod(map, put, k2, v2);
    if (p1) e->DeleteLocalRef(p1);
    if (p2) e->DeleteLocalRef(p2);
    e->DeleteLocalRef(k1);
    e->DeleteLocalRef(v1);
    e->DeleteLocalRef(k2);
    e->DeleteLocalRef(v2);
  }
  e->DeleteLocalRef(cls);
  return map;
}

static jobject jni_drm_get_provision_request(JNIEnv *e, jobject /*self*/,
                                             jint /*cert_type*/, jstring /*cert_authority*/) {
  jclass pr_cls = e->FindClass("android/media/MediaDrm$ProvisionRequest");
  if (!pr_cls) return nullptr;
  jmethodID ctor = e->GetMethodID(pr_cls, "<init>", "()V");
  jfieldID f_data = e->GetFieldID(pr_cls, "mData", "[B");
  jfieldID f_url = e->GetFieldID(pr_cls, "mDefaultUrl", "Ljava/lang/String;");
  jobject obj = ctor ? e->NewObject(pr_cls, ctor) : nullptr;
  if (obj) {
    const char *req = "{\"signedRequest\":\"saildroid-provision\"}";
    jbyteArray jdata = vec_to_jba(e, reinterpret_cast<const uint8_t *>(req), strlen(req));
    jstring jurl = e->NewStringUTF("https://www.googleapis.com/certificateprovisioning/v1/devicecertificates/create");
    if (f_data && jdata) e->SetObjectField(obj, f_data, jdata);
    if (f_url && jurl) e->SetObjectField(obj, f_url, jurl);
    if (jdata) e->DeleteLocalRef(jdata);
    if (jurl) e->DeleteLocalRef(jurl);
  }
  e->DeleteLocalRef(pr_cls);
  return obj;
}

static jobject jni_drm_provide_provision_response(JNIEnv *e, jobject /*self*/, jbyteArray resp_arr) {
  if (!resp_arr) {
    throw_jni(e, "android/media/DeniedByServerException", "Empty provision response");
    return nullptr;
  }
  jclass cert_cls = e->FindClass("android/media/MediaDrm$Certificate");
  if (!cert_cls) return nullptr;
  jmethodID ctor = e->GetMethodID(cert_cls, "<init>", "()V");
  jfieldID f_key = e->GetFieldID(cert_cls, "mWrappedKey", "[B");
  jfieldID f_cert = e->GetFieldID(cert_cls, "mCertificateData", "[B");
  jobject obj = ctor ? e->NewObject(cert_cls, ctor) : nullptr;
  if (obj) {
    jbyteArray empty = vec_to_jba(e, nullptr, 0);
    if (f_key && empty) e->SetObjectField(obj, f_key, empty);
    if (f_cert) e->SetObjectField(obj, f_cert, resp_arr);
    if (empty) e->DeleteLocalRef(empty);
  }
  e->DeleteLocalRef(cert_cls);
  return obj;
}

static jobject make_empty_arraylist(JNIEnv *e) {
  jclass cls = e->FindClass("java/util/ArrayList");
  if (!cls) return nullptr;
  jmethodID ctor = e->GetMethodID(cls, "<init>", "()V");
  jobject list = ctor ? e->NewObject(cls, ctor) : nullptr;
  e->DeleteLocalRef(cls);
  return list;
}

static jobject jni_drm_get_secure_stops(JNIEnv *e, jobject) { return make_empty_arraylist(e); }
static jobject jni_drm_get_secure_stop_ids(JNIEnv *e, jobject) { return make_empty_arraylist(e); }
static jbyteArray jni_drm_get_secure_stop(JNIEnv *e, jobject, jbyteArray) {
  return vec_to_jba(e, nullptr, 0);
}
static void jni_drm_release_secure_stops(JNIEnv *, jobject, jbyteArray) {}
static void jni_drm_remove_secure_stop(JNIEnv *, jobject, jbyteArray) {}
static void jni_drm_remove_all_secure_stops(JNIEnv *, jobject) {}

static jint jni_drm_get_connected_hdcp(JNIEnv *, jobject) { return kHdcpNone; }
static jint jni_drm_get_max_hdcp(JNIEnv *, jobject) { return kHdcpNone; }

static jint jni_drm_get_open_session_count(JNIEnv *e, jobject self) {
  auto *inst = get_drm(e, self);
  if (!inst) return 0;
  std::lock_guard<std::mutex> g(inst->mu);
  return static_cast<jint>(inst->sessions.size());
}

static jint jni_drm_get_max_session_count(JNIEnv *, jobject) { return 16; }

static jint jni_drm_get_security_level(JNIEnv *e, jobject self, jbyteArray sid_arr) {
  auto *inst = get_drm(e, self);
  if (!inst || !sid_arr) return kSecurityLevelSwSecureCrypto;
  auto sid = jba_to_vec(e, sid_arr);
  std::string key(reinterpret_cast<const char *>(sid.data()), sid.size());
  std::lock_guard<std::mutex> g(inst->mu);
  auto it = inst->sessions.find(key);
  return (it != inst->sessions.end()) ? it->second.security_level : kSecurityLevelSwSecureCrypto;
}

static jstring jni_drm_get_prop_string(JNIEnv *e, jobject self, jstring jname) {
  auto *inst = get_drm(e, self);
  if (!inst || !jname) {
    throw_jni(e, "java/lang/IllegalArgumentException", "Invalid property name");
    return nullptr;
  }
  std::string name = jstr_utf(e, jname);
  std::lock_guard<std::mutex> g(inst->mu);
  if (name == "numberOfOpenSessions") {
    std::string cnt = std::to_string(inst->sessions.size());
    return e->NewStringUTF(cnt.c_str());
  }
  auto it = inst->str_props.find(name);
  if (it == inst->str_props.end()) {
    throw_jni(e, "java/lang/IllegalArgumentException", ("Unknown property: " + name).c_str());
    return nullptr;
  }
  return e->NewStringUTF(it->second.c_str());
}

static void jni_drm_set_prop_string(JNIEnv *e, jobject self, jstring jname, jstring jval) {
  auto *inst = get_drm(e, self);
  if (!inst || !jname || !jval) {
    throw_jni(e, "java/lang/IllegalArgumentException", "Invalid property");
    return;
  }
  std::lock_guard<std::mutex> g(inst->mu);
  inst->str_props[jstr_utf(e, jname)] = jstr_utf(e, jval);
}

static jbyteArray jni_drm_get_prop_bytes(JNIEnv *e, jobject self, jstring jname) {
  auto *inst = get_drm(e, self);
  if (!inst || !jname) {
    throw_jni(e, "java/lang/IllegalArgumentException", "Invalid property name");
    return nullptr;
  }
  std::string name = jstr_utf(e, jname);
  std::lock_guard<std::mutex> g(inst->mu);
  auto it = inst->byte_props.find(name);
  if (it == inst->byte_props.end()) {
    throw_jni(e, "java/lang/IllegalArgumentException", ("Unknown byte property: " + name).c_str());
    return nullptr;
  }
  return vec_to_jba(e, it->second.data(), it->second.size());
}

static void jni_drm_set_prop_bytes(JNIEnv *e, jobject self, jstring jname, jbyteArray jval) {
  auto *inst = get_drm(e, self);
  if (!inst || !jname || !jval) {
    throw_jni(e, "java/lang/IllegalArgumentException", "Invalid byte property");
    return;
  }
  std::lock_guard<std::mutex> g(inst->mu);
  inst->byte_props[jstr_utf(e, jname)] = jba_to_vec(e, jval);
}

static jobject jni_drm_get_metrics(JNIEnv *e, jobject) {
  jclass cls = e->FindClass("android/os/PersistableBundle");
  if (!cls) return nullptr;
  jmethodID ctor = e->GetMethodID(cls, "<init>", "()V");
  jobject b = ctor ? e->NewObject(cls, ctor) : nullptr;
  e->DeleteLocalRef(cls);
  return b;
}

static void jni_drm_set_cipher_algo(JNIEnv *e, jclass, jobject drm_obj,
                                    jbyteArray sid_arr, jstring jalgo) {
  auto *inst = get_drm(e, drm_obj);
  if (!inst || !sid_arr || !jalgo) return;
  auto sid = jba_to_vec(e, sid_arr);
  std::string key(reinterpret_cast<const char *>(sid.data()), sid.size());
  std::lock_guard<std::mutex> g(inst->mu);
  auto it = inst->sessions.find(key);
  if (it != inst->sessions.end()) it->second.cipher_algo = jstr_utf(e, jalgo);
}

static void jni_drm_set_mac_algo(JNIEnv *e, jclass, jobject drm_obj,
                                 jbyteArray sid_arr, jstring jalgo) {
  auto *inst = get_drm(e, drm_obj);
  if (!inst || !sid_arr || !jalgo) return;
  auto sid = jba_to_vec(e, sid_arr);
  std::string key(reinterpret_cast<const char *>(sid.data()), sid.size());
  std::lock_guard<std::mutex> g(inst->mu);
  auto it = inst->sessions.find(key);
  if (it != inst->sessions.end()) it->second.mac_algo = jstr_utf(e, jalgo);
}

static bool aes_cbc_nopad(bool encrypt, const std::vector<uint8_t> &key,
                          const std::vector<uint8_t> &iv,
                          const uint8_t *in, size_t len,
                          std::vector<uint8_t> &out) {
  if (key.size() < 16 || iv.size() < 16 || (len % 16) != 0) return false;
  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  if (!ctx) return false;
  out.resize(len + 16);
  int outl1 = 0, outl2 = 0;
  bool ok = EVP_CipherInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key.data(), iv.data(),
                              encrypt ? 1 : 0) == 1 &&
            EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
            (len == 0 || EVP_CipherUpdate(ctx, out.data(), &outl1, in, static_cast<int>(len)) == 1) &&
            EVP_CipherFinal_ex(ctx, out.data() + outl1, &outl2) == 1;
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) return false;
  out.resize(static_cast<size_t>(outl1 + outl2));
  return true;
}

static jbyteArray jni_drm_cipher(JNIEnv *e, jobject drm_obj, bool encrypt,
                                 jbyteArray sid_arr, jbyteArray kid_arr,
                                 jbyteArray input_arr, jbyteArray iv_arr) {
  auto *inst = get_drm(e, drm_obj);
  if (!inst || !sid_arr || !kid_arr || !input_arr || !iv_arr) {
    throw_jni(e, "java/lang/IllegalArgumentException", "Null CryptoSession argument");
    return nullptr;
  }
  auto sid = jba_to_vec(e, sid_arr);
  auto kid = jba_to_vec(e, kid_arr);
  auto input = jba_to_vec(e, input_arr);
  auto iv = jba_to_vec(e, iv_arr);
  std::vector<uint8_t> key;
  {
    std::lock_guard<std::mutex> g(inst->mu);
    std::string skey(reinterpret_cast<const char *>(sid.data()), sid.size());
    auto it = inst->sessions.find(skey);
    if (it == inst->sessions.end()) {
      throw_jni(e, "java/lang/IllegalStateException", "Session not open");
      return nullptr;
    }
    key = inst->resolve_key_locked(it->second, kid, 16);
  }
  std::vector<uint8_t> out;
  if (!aes_cbc_nopad(encrypt, key, iv, input.data(), input.size(), out)) {
    throw_jni(e, "java/lang/IllegalArgumentException", "AES-CBC block alignment invalid");
    return nullptr;
  }
  return vec_to_jba(e, out.data(), out.size());
}

static jbyteArray jni_drm_encrypt(JNIEnv *e, jclass, jobject drm_obj, jbyteArray sid,
                                  jbyteArray kid, jbyteArray input, jbyteArray iv) {
  return jni_drm_cipher(e, drm_obj, true, sid, kid, input, iv);
}

static jbyteArray jni_drm_decrypt(JNIEnv *e, jclass, jobject drm_obj, jbyteArray sid,
                                  jbyteArray kid, jbyteArray input, jbyteArray iv) {
  return jni_drm_cipher(e, drm_obj, false, sid, kid, input, iv);
}

static jbyteArray jni_drm_sign(JNIEnv *e, jclass, jobject drm_obj, jbyteArray sid_arr,
                               jbyteArray kid_arr, jbyteArray msg_arr) {
  auto *inst = get_drm(e, drm_obj);
  if (!inst || !sid_arr || !kid_arr || !msg_arr) {
    throw_jni(e, "java/lang/IllegalArgumentException", "Null sign argument");
    return nullptr;
  }
  auto sid = jba_to_vec(e, sid_arr);
  auto kid = jba_to_vec(e, kid_arr);
  auto msg = jba_to_vec(e, msg_arr);
  std::vector<uint8_t> key;
  {
    std::lock_guard<std::mutex> g(inst->mu);
    std::string skey(reinterpret_cast<const char *>(sid.data()), sid.size());
    auto it = inst->sessions.find(skey);
    if (it == inst->sessions.end()) {
      throw_jni(e, "java/lang/IllegalStateException", "Session not open");
      return nullptr;
    }
    key = inst->resolve_key_locked(it->second, kid, 32);
  }
  uint8_t mac[32] = {0};
  unsigned int mac_len = 0;
  HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
       msg.data(), msg.size(), mac, &mac_len);
  return vec_to_jba(e, mac, mac_len);
}

static jboolean jni_drm_verify(JNIEnv *e, jclass cls, jobject drm_obj, jbyteArray sid_arr,
                               jbyteArray kid_arr, jbyteArray msg_arr, jbyteArray sig_arr) {
  jbyteArray expected_arr = jni_drm_sign(e, cls, drm_obj, sid_arr, kid_arr, msg_arr);
  if (!expected_arr || e->ExceptionCheck()) return JNI_FALSE;
  auto expected = jba_to_vec(e, expected_arr);
  e->DeleteLocalRef(expected_arr);
  auto sig = jba_to_vec(e, sig_arr);
  if (expected.size() != sig.size() || expected.empty()) return JNI_FALSE;
  return CRYPTO_memcmp(expected.data(), sig.data(), expected.size()) == 0 ? JNI_TRUE : JNI_FALSE;
}

static jbyteArray jni_drm_sign_rsa(JNIEnv *e, jclass, jobject, jbyteArray, jstring,
                                   jbyteArray, jbyteArray) {
  throw_jni(e, "java/lang/UnsupportedOperationException", "signRSA requires OEM provisioning key");
  return nullptr;
}

// ---- MediaCrypto JNI methods ----
static void jni_crypto_native_init(JNIEnv *, jclass) {}

static jboolean jni_crypto_is_supported(JNIEnv *e, jclass, jbyteArray uuid_arr) {
  auto uuid = jba_to_vec(e, uuid_arr);
  return classify_uuid(uuid.data(), uuid.size()) != DrmScheme::Unsupported ? JNI_TRUE : JNI_FALSE;
}

static void jni_crypto_native_setup(JNIEnv *e, jobject self, jbyteArray uuid_arr, jbyteArray init_arr) {
  auto uuid = jba_to_vec(e, uuid_arr);
  DrmScheme sc = classify_uuid(uuid.data(), uuid.size());
  if (sc == DrmScheme::Unsupported) {
    throw_jni(e, "android/media/MediaCryptoException", "Unsupported MediaCrypto scheme UUID");
    return;
  }
  auto *mc = new SdMediaCryptoInstance();
  mc->scheme = sc;
  mc->session_id = jba_to_vec(e, init_arr);
  if (g_crypto_ctx_field) {
    e->SetLongField(self, g_crypto_ctx_field,
                    static_cast<jlong>(reinterpret_cast<uintptr_t>(mc)));
  }
}

static void jni_crypto_release(JNIEnv *e, jobject self) {
  if (!g_crypto_ctx_field || !self) return;
  auto *mc = reinterpret_cast<SdMediaCryptoInstance *>(
      static_cast<uintptr_t>(e->GetLongField(self, g_crypto_ctx_field)));
  e->SetLongField(self, g_crypto_ctx_field, 0);
  delete mc;
}

static void jni_crypto_native_finalize(JNIEnv *e, jobject self) {
  jni_crypto_release(e, self);
}

static jboolean jni_crypto_requires_secure(JNIEnv *, jobject, jstring) {
  // Widevine L3 and ClearKey decode on normal non-secure decoders.
  return JNI_FALSE;
}

static void jni_crypto_set_session(JNIEnv *e, jobject self, jbyteArray sid_arr) {
  if (!g_crypto_ctx_field || !self) return;
  auto *mc = reinterpret_cast<SdMediaCryptoInstance *>(
      static_cast<uintptr_t>(e->GetLongField(self, g_crypto_ctx_field)));
  if (!mc || !sid_arr) {
    throw_jni(e, "android/media/MediaCryptoException", "Invalid MediaDrm session");
    return;
  }
  mc->session_id = jba_to_vec(e, sid_arr);
}

} // namespace

// ============================================================================
// JNI Registration Entrypoint (called from sd_install_media_extras_jni)
// ============================================================================
extern "C" void sd_install_mediadrm_jni(JNIEnv *e, JavaVM *jvm) {
  g_drm_jvm = jvm;

  if (jclass drm_cls = e->FindClass("android/media/MediaDrm")) {
    g_drm_ctx_field = e->GetFieldID(drm_cls, "mNativeContext", "J");
    if (e->ExceptionCheck()) e->ExceptionClear();
    if (g_drm_ctx_field) {
      static const JNINativeMethod drm_methods[] = {
          {(char *)"native_init", (char *)"()V", (void *)jni_drm_native_init},
          {(char *)"native_setup", (char *)"(Ljava/lang/Object;[BLjava/lang/String;)V", (void *)jni_drm_native_setup},
          {(char *)"native_release", (char *)"()V", (void *)jni_drm_native_release},
          {(char *)"isCryptoSchemeSupportedNative", (char *)"([BLjava/lang/String;)Z", (void *)jni_drm_is_supported},
          {(char *)"openSession", (char *)"(I)[B", (void *)jni_drm_open_session},
          {(char *)"closeSession", (char *)"([B)V", (void *)jni_drm_close_session},
          {(char *)"getKeyRequest", (char *)"([B[BLjava/lang/String;ILjava/util/HashMap;)Landroid/media/MediaDrm$KeyRequest;", (void *)jni_drm_get_key_request},
          {(char *)"provideKeyResponse", (char *)"([B[B)[B", (void *)jni_drm_provide_key_response},
          {(char *)"restoreKeys", (char *)"([B[B)V", (void *)jni_drm_restore_keys},
          {(char *)"removeKeys", (char *)"([B)V", (void *)jni_drm_remove_keys},
          {(char *)"queryKeyStatus", (char *)"([B)Ljava/util/HashMap;", (void *)jni_drm_query_key_status},
          {(char *)"getProvisionRequestNative", (char *)"(ILjava/lang/String;)Landroid/media/MediaDrm$ProvisionRequest;", (void *)jni_drm_get_provision_request},
          {(char *)"provideProvisionResponseNative", (char *)"([B)Landroid/media/MediaDrm$Certificate;", (void *)jni_drm_provide_provision_response},
          {(char *)"getSecureStops", (char *)"()Ljava/util/List;", (void *)jni_drm_get_secure_stops},
          {(char *)"getSecureStopIds", (char *)"()Ljava/util/List;", (void *)jni_drm_get_secure_stop_ids},
          {(char *)"getSecureStop", (char *)"([B)[B", (void *)jni_drm_get_secure_stop},
          {(char *)"releaseSecureStops", (char *)"([B)V", (void *)jni_drm_release_secure_stops},
          {(char *)"removeSecureStop", (char *)"([B)V", (void *)jni_drm_remove_secure_stop},
          {(char *)"removeAllSecureStops", (char *)"()V", (void *)jni_drm_remove_all_secure_stops},
          {(char *)"getConnectedHdcpLevel", (char *)"()I", (void *)jni_drm_get_connected_hdcp},
          {(char *)"getMaxHdcpLevel", (char *)"()I", (void *)jni_drm_get_max_hdcp},
          {(char *)"getOpenSessionCount", (char *)"()I", (void *)jni_drm_get_open_session_count},
          {(char *)"getMaxSessionCount", (char *)"()I", (void *)jni_drm_get_max_session_count},
          {(char *)"getSecurityLevel", (char *)"([B)I", (void *)jni_drm_get_security_level},
          {(char *)"getPropertyString", (char *)"(Ljava/lang/String;)Ljava/lang/String;", (void *)jni_drm_get_prop_string},
          {(char *)"setPropertyString", (char *)"(Ljava/lang/String;Ljava/lang/String;)V", (void *)jni_drm_set_prop_string},
          {(char *)"getPropertyByteArray", (char *)"(Ljava/lang/String;)[B", (void *)jni_drm_get_prop_bytes},
          {(char *)"setPropertyByteArray", (char *)"(Ljava/lang/String;[B)V", (void *)jni_drm_set_prop_bytes},
          {(char *)"getMetricsNative", (char *)"()Landroid/os/PersistableBundle;", (void *)jni_drm_get_metrics},
          {(char *)"setCipherAlgorithmNative", (char *)"(Landroid/media/MediaDrm;[BLjava/lang/String;)V", (void *)jni_drm_set_cipher_algo},
          {(char *)"setMacAlgorithmNative", (char *)"(Landroid/media/MediaDrm;[BLjava/lang/String;)V", (void *)jni_drm_set_mac_algo},
          {(char *)"encryptNative", (char *)"(Landroid/media/MediaDrm;[B[B[B[B)[B", (void *)jni_drm_encrypt},
          {(char *)"decryptNative", (char *)"(Landroid/media/MediaDrm;[B[B[B[B)[B", (void *)jni_drm_decrypt},
          {(char *)"signNative", (char *)"(Landroid/media/MediaDrm;[B[B[B)[B", (void *)jni_drm_sign},
          {(char *)"verifyNative", (char *)"(Landroid/media/MediaDrm;[B[B[B[B)Z", (void *)jni_drm_verify},
          {(char *)"signRSANative", (char *)"(Landroid/media/MediaDrm;[BLjava/lang/String;[B[B)[B", (void *)jni_drm_sign_rsa},
      };
      if (e->RegisterNatives(drm_cls, drm_methods, sizeof(drm_methods) / sizeof(drm_methods[0])) < 0) {
        e->ExceptionClear();
      }
    }
    e->DeleteLocalRef(drm_cls);
  } else {
    e->ExceptionClear();
  }

  if (jclass mc_cls = e->FindClass("android/media/MediaCrypto")) {
    g_crypto_ctx_field = e->GetFieldID(mc_cls, "mNativeContext", "J");
    if (e->ExceptionCheck()) e->ExceptionClear();
    if (g_crypto_ctx_field) {
      static const JNINativeMethod mc_methods[] = {
          {(char *)"native_init", (char *)"()V", (void *)jni_crypto_native_init},
          {(char *)"native_setup", (char *)"([B[B)V", (void *)jni_crypto_native_setup},
          {(char *)"native_finalize", (char *)"()V", (void *)jni_crypto_native_finalize},
          {(char *)"release", (char *)"()V", (void *)jni_crypto_release},
          {(char *)"isCryptoSchemeSupportedNative", (char *)"([B)Z", (void *)jni_crypto_is_supported},
          {(char *)"requiresSecureDecoderComponent", (char *)"(Ljava/lang/String;)Z", (void *)jni_crypto_requires_secure},
          {(char *)"setMediaDrmSession", (char *)"([B)V", (void *)jni_crypto_set_session},
      };
      if (e->RegisterNatives(mc_cls, mc_methods, sizeof(mc_methods) / sizeof(mc_methods[0])) < 0) {
        e->ExceptionClear();
      }
    }
    e->DeleteLocalRef(mc_cls);
  } else {
    e->ExceptionClear();
  }
}

// ============================================================================
// NDK libmediandk.so AMediaDrm_* and AMediaCrypto_* C exports
// ============================================================================
extern "C" {

struct SdAMediaDrmByteArray {
  const uint8_t *data;
  size_t length;
};

struct SdAMediaDrmKeyValue {
  const char *mKey;
  const char *mValue;
};

bool sd_AMediaCrypto_isCryptoSchemeSupported(const uint8_t *uuid) {
  return classify_uuid(uuid, 16) != DrmScheme::Unsupported;
}

bool sd_AMediaCrypto_requiresSecureDecoderComponent(const char * /*mime*/) {
  return false;
}

void *sd_AMediaCrypto_new(const uint8_t *uuid, const void *initData, size_t initDataSize) {
  DrmScheme sc = classify_uuid(uuid, 16);
  if (sc == DrmScheme::Unsupported) return nullptr;
  auto *mc = new SdMediaCryptoInstance();
  mc->scheme = sc;
  if (initData && initDataSize > 0) {
    const auto *p = static_cast<const uint8_t *>(initData);
    mc->session_id.assign(p, p + initDataSize);
  }
  return mc;
}

void sd_AMediaCrypto_delete(void *crypto) {
  delete static_cast<SdMediaCryptoInstance *>(crypto);
}

bool sd_AMediaDrm_isCryptoSchemeSupported(const uint8_t *uuid, const char * /*mimeType*/) {
  return classify_uuid(uuid, 16) != DrmScheme::Unsupported;
}

void *sd_AMediaDrm_createByUUID(const uint8_t *uuid) {
  DrmScheme sc = classify_uuid(uuid, 16);
  if (sc == DrmScheme::Unsupported) return nullptr;
  return new SdMediaDrmInstance(sc, "");
}

void sd_AMediaDrm_release(void *drm) {
  delete static_cast<SdMediaDrmInstance *>(drm);
}

int32_t sd_AMediaDrm_setOnEventListener(void *drm, void *listener) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  inst->ndk_event_listener = listener;
  return kAMediaOk;
}

int32_t sd_AMediaDrm_openSession(void *drm, SdAMediaDrmByteArray *id) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !id) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  inst->last_ndk_session_id = inst->open_session_locked(kSecurityLevelSwSecureCrypto);
  id->data = reinterpret_cast<const uint8_t *>(inst->last_ndk_session_id.data());
  id->length = inst->last_ndk_session_id.size();
  return kAMediaOk;
}

int32_t sd_AMediaDrm_closeSession(void *drm, const SdAMediaDrmByteArray *id) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !id || !id->data) return kAMediaErrorInvalidParameter;
  std::string key(reinterpret_cast<const char *>(id->data), id->length);
  std::lock_guard<std::mutex> g(inst->mu);
  return inst->sessions.erase(key) > 0 ? kAMediaOk : kAMediaDrmSessionNotOpened;
}

int32_t sd_AMediaDrm_getKeyRequest(void *drm, const SdAMediaDrmByteArray *scope,
                                   const uint8_t *init, size_t initSize,
                                   const char * /*mimeType*/, int /*keyType*/,
                                   const SdAMediaDrmKeyValue * /*optionalParameters*/,
                                   size_t /*numOptionalParameters*/,
                                   const uint8_t **keyRequest, size_t *keyRequestSize) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !scope || !keyRequest || !keyRequestSize) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  if (inst->scheme == DrmScheme::ClearKey) {
    std::string ck = build_clearkey_request(init, initSize);
    inst->last_ndk_key_req.assign(ck.begin(), ck.end());
  } else if (init && initSize > 0) {
    inst->last_ndk_key_req.assign(init, init + initSize);
  } else {
    inst->last_ndk_key_req = {0x08, 0x01};
  }
  *keyRequest = inst->last_ndk_key_req.data();
  *keyRequestSize = inst->last_ndk_key_req.size();
  return kAMediaOk;
}

int32_t sd_AMediaDrm_provideKeyResponse(void *drm, const SdAMediaDrmByteArray *scope,
                                        const uint8_t *response, size_t responseSize,
                                        SdAMediaDrmByteArray *keySetId) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !scope || !scope->data || !response) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  std::string sid(reinterpret_cast<const char *>(scope->data), scope->length);
  auto it = inst->sessions.find(sid);
  if (it != inst->sessions.end() && inst->scheme == DrmScheme::ClearKey) {
    parse_clearkey_jwk_response(response, responseSize, it->second.keys);
  }
  inst->last_ndk_keyset_id = "ksid-1";
  if (keySetId) {
    keySetId->data = reinterpret_cast<const uint8_t *>(inst->last_ndk_keyset_id.data());
    keySetId->length = inst->last_ndk_keyset_id.size();
  }
  return kAMediaOk;
}

int32_t sd_AMediaDrm_restoreKeys(void *drm, const SdAMediaDrmByteArray *id,
                                 const SdAMediaDrmByteArray *keySetId) {
  if (!drm || !id || !keySetId) return kAMediaErrorInvalidParameter;
  return kAMediaOk;
}

int32_t sd_AMediaDrm_removeKeys(void *drm, const SdAMediaDrmByteArray *id) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !id || !id->data) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  std::string sid(reinterpret_cast<const char *>(id->data), id->length);
  auto it = inst->sessions.find(sid);
  if (it == inst->sessions.end()) return kAMediaDrmSessionNotOpened;
  it->second.keys.clear();
  return kAMediaOk;
}

int32_t sd_AMediaDrm_queryKeyStatus(void *drm, const SdAMediaDrmByteArray *id,
                                    SdAMediaDrmKeyValue * /*keyStatus*/, size_t *numPairs) {
  if (!drm || !id || !numPairs) return kAMediaErrorInvalidParameter;
  *numPairs = 0;
  return kAMediaOk;
}

int32_t sd_AMediaDrm_getProvisionRequest(void *drm, const uint8_t **provisionRequest,
                                         size_t *provisionRequestSize, const char **serverUrl) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !provisionRequest || !provisionRequestSize || !serverUrl) {
    return kAMediaErrorInvalidParameter;
  }
  std::lock_guard<std::mutex> g(inst->mu);
  const char *req = "{\"signedRequest\":\"saildroid-provision\"}";
  inst->last_ndk_prov_req.assign(req, req + strlen(req));
  inst->last_ndk_prov_url =
      "https://www.googleapis.com/certificateprovisioning/v1/devicecertificates/create";
  *provisionRequest = inst->last_ndk_prov_req.data();
  *provisionRequestSize = inst->last_ndk_prov_req.size();
  *serverUrl = inst->last_ndk_prov_url.c_str();
  return kAMediaOk;
}

int32_t sd_AMediaDrm_provideProvisionResponse(void *drm, const uint8_t *response,
                                              size_t responseSize) {
  if (!drm || !response || responseSize == 0) return kAMediaErrorInvalidParameter;
  return kAMediaOk;
}

int32_t sd_AMediaDrm_getSecureStops(void *drm, SdAMediaDrmByteArray * /*secureStops*/,
                                    size_t *numSecureStops) {
  if (!drm || !numSecureStops) return kAMediaErrorInvalidParameter;
  *numSecureStops = 0;
  return kAMediaOk;
}

int32_t sd_AMediaDrm_releaseSecureStops(void *drm, const SdAMediaDrmByteArray *ssRelease) {
  if (!drm || !ssRelease) return kAMediaErrorInvalidParameter;
  return kAMediaOk;
}

int32_t sd_AMediaDrm_getPropertyString(void *drm, const char *propertyName,
                                       const char **propertyValue) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !propertyName || !propertyValue) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  std::string name(propertyName);
  if (name == "numberOfOpenSessions") {
    inst->last_ndk_str = std::to_string(inst->sessions.size());
    *propertyValue = inst->last_ndk_str.c_str();
    return kAMediaOk;
  }
  auto it = inst->str_props.find(name);
  if (it == inst->str_props.end()) return kAMediaErrorInvalidParameter;
  inst->last_ndk_str = it->second;
  *propertyValue = inst->last_ndk_str.c_str();
  return kAMediaOk;
}

int32_t sd_AMediaDrm_getPropertyByteArray(void *drm, const char *propertyName,
                                          SdAMediaDrmByteArray *propertyValue) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !propertyName || !propertyValue) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  auto it = inst->byte_props.find(propertyName);
  if (it == inst->byte_props.end()) return kAMediaErrorInvalidParameter;
  inst->last_ndk_bytes = it->second;
  propertyValue->data = inst->last_ndk_bytes.data();
  propertyValue->length = inst->last_ndk_bytes.size();
  return kAMediaOk;
}

int32_t sd_AMediaDrm_setPropertyString(void *drm, const char *propertyName, const char *value) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !propertyName || !value) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  inst->str_props[propertyName] = value;
  return kAMediaOk;
}

int32_t sd_AMediaDrm_setPropertyByteArray(void *drm, const char *propertyName,
                                          const uint8_t *value, size_t valueSize) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !propertyName || (!value && valueSize > 0)) return kAMediaErrorInvalidParameter;
  std::lock_guard<std::mutex> g(inst->mu);
  inst->byte_props[propertyName] =
      value ? std::vector<uint8_t>(value, value + valueSize) : std::vector<uint8_t>{};
  return kAMediaOk;
}

static int32_t ndk_drm_cipher(void *drm, bool encrypt, const SdAMediaDrmByteArray *sessionId,
                              const uint8_t *keyId, const uint8_t *iv,
                              const uint8_t *input, uint8_t *output, size_t dataSize) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !sessionId || !sessionId->data || !keyId || !iv || !input || !output) {
    return kAMediaErrorInvalidParameter;
  }
  std::vector<uint8_t> key;
  {
    std::lock_guard<std::mutex> g(inst->mu);
    std::string skey(reinterpret_cast<const char *>(sessionId->data), sessionId->length);
    auto it = inst->sessions.find(skey);
    if (it == inst->sessions.end()) return kAMediaDrmSessionNotOpened;
    key = inst->resolve_key_locked(it->second, std::vector<uint8_t>(keyId, keyId + 16), 16);
  }
  std::vector<uint8_t> out;
  if (!aes_cbc_nopad(encrypt, key, std::vector<uint8_t>(iv, iv + 16), input, dataSize, out) ||
      out.size() != dataSize) {
    return kAMediaErrorInvalidParameter;
  }
  memcpy(output, out.data(), dataSize);
  return kAMediaOk;
}

int32_t sd_AMediaDrm_encrypt(void *drm, const SdAMediaDrmByteArray *sessionId,
                             const char * /*cipherAlgorithm*/, uint8_t *keyId, uint8_t *iv,
                             const uint8_t *input, uint8_t *output, size_t dataSize) {
  return ndk_drm_cipher(drm, true, sessionId, keyId, iv, input, output, dataSize);
}

int32_t sd_AMediaDrm_decrypt(void *drm, const SdAMediaDrmByteArray *sessionId,
                             const char * /*cipherAlgorithm*/, uint8_t *keyId, uint8_t *iv,
                             const uint8_t *input, uint8_t *output, size_t dataSize) {
  return ndk_drm_cipher(drm, false, sessionId, keyId, iv, input, output, dataSize);
}

int32_t sd_AMediaDrm_sign(void *drm, const SdAMediaDrmByteArray *sessionId,
                          const char * /*macAlgorithm*/, uint8_t *keyId,
                          const uint8_t *message, size_t messageSize,
                          uint8_t *signature, size_t *signatureSize) {
  auto *inst = static_cast<SdMediaDrmInstance *>(drm);
  if (!inst || !sessionId || !sessionId->data || !keyId || !message || !signature ||
      !signatureSize || *signatureSize < 32) {
    return kAMediaErrorInvalidParameter;
  }
  std::vector<uint8_t> key;
  {
    std::lock_guard<std::mutex> g(inst->mu);
    std::string skey(reinterpret_cast<const char *>(sessionId->data), sessionId->length);
    auto it = inst->sessions.find(skey);
    if (it == inst->sessions.end()) return kAMediaDrmSessionNotOpened;
    key = inst->resolve_key_locked(it->second, std::vector<uint8_t>(keyId, keyId + 16), 32);
  }
  unsigned int mac_len = 0;
  HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
       message, messageSize, signature, &mac_len);
  *signatureSize = mac_len;
  return kAMediaOk;
}

int32_t sd_AMediaDrm_verify(void *drm, const SdAMediaDrmByteArray *sessionId,
                            const char *macAlgorithm, uint8_t *keyId,
                            const uint8_t *message, size_t messageSize,
                            const uint8_t *signature, size_t signatureSize) {
  if (!signature || signatureSize != 32) return kAMediaErrorInvalidParameter;
  uint8_t expected[32] = {0};
  size_t exp_len = sizeof(expected);
  int32_t rc = sd_AMediaDrm_sign(drm, sessionId, macAlgorithm, keyId, message, messageSize,
                                 expected, &exp_len);
  if (rc != kAMediaOk) return rc;
  return CRYPTO_memcmp(expected, signature, 32) == 0 ? kAMediaOk : kAMediaErrorInvalidParameter;
}

} // extern "C"
