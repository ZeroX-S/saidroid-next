#include <jni.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "../private-blob-store.hpp"

namespace {

// API 28 KeyStore response codes (android.security.KeyStore)
constexpr int32_t KS_NO_ERROR = 1;
constexpr int32_t KS_SYSTEM_ERROR = 4;
constexpr int32_t KS_PERMISSION_DENIED = 6;
constexpr int32_t KS_KEY_NOT_FOUND = 7;
constexpr int32_t KS_VALUE_CORRUPTED = 8;

// API 28 Keymaster tag types (android.security.keymaster.KeymasterDefs)
constexpr uint32_t KM_TAG_TYPE_MASK = 0xF0000000U;
constexpr uint32_t KM_ENUM = 0x10000000U;
constexpr uint32_t KM_ENUM_REP = 0x20000000U;
constexpr uint32_t KM_UINT = 0x30000000U;
constexpr uint32_t KM_UINT_REP = 0x40000000U;
constexpr uint32_t KM_ULONG = 0x50000000U;
constexpr uint32_t KM_DATE = 0x60000000U;
constexpr uint32_t KM_BOOL = 0x70000000U;
constexpr uint32_t KM_BYTES = 0x90000000U;
constexpr uint32_t KM_ULONG_REP = 0xA0000000U;

// Keymaster tags
constexpr uint32_t KM_TAG_PURPOSE = KM_ENUM_REP | 1;
constexpr uint32_t KM_TAG_ALGORITHM = KM_ENUM | 2;
constexpr uint32_t KM_TAG_KEY_SIZE = KM_UINT | 3;
constexpr uint32_t KM_TAG_BLOCK_MODE = KM_ENUM_REP | 4;
constexpr uint32_t KM_TAG_DIGEST = KM_ENUM_REP | 5;
constexpr uint32_t KM_TAG_PADDING = KM_ENUM_REP | 6;
constexpr uint32_t KM_TAG_CALLER_NONCE = KM_BOOL | 7;
constexpr uint32_t KM_TAG_MIN_MAC_LENGTH = KM_UINT | 8;
constexpr uint32_t KM_TAG_EC_CURVE = KM_ENUM | 10;
constexpr uint32_t KM_TAG_RSA_PUBLIC_EXPONENT = KM_ULONG | 200;
constexpr uint32_t KM_TAG_ACTIVE_DATETIME = KM_DATE | 400;
constexpr uint32_t KM_TAG_ORIGINATION_EXPIRE_DATETIME = KM_DATE | 401;
constexpr uint32_t KM_TAG_USAGE_EXPIRE_DATETIME = KM_DATE | 402;
constexpr uint32_t KM_TAG_NO_AUTH_REQUIRED = KM_BOOL | 503;
constexpr uint32_t KM_TAG_CREATION_DATETIME = KM_DATE | 701;
constexpr uint32_t KM_TAG_ORIGIN = KM_ENUM | 702;
constexpr uint32_t KM_TAG_OS_VERSION = KM_UINT | 705;
constexpr uint32_t KM_TAG_OS_PATCHLEVEL = KM_UINT | 706;
constexpr uint32_t KM_TAG_ATTESTATION_CHALLENGE = KM_BYTES | 708;
constexpr uint32_t KM_TAG_ATTESTATION_APPLICATION_ID = KM_BYTES | 709;
constexpr uint32_t KM_TAG_ATTESTATION_ID_BRAND = KM_BYTES | 710;
constexpr uint32_t KM_TAG_ATTESTATION_ID_DEVICE = KM_BYTES | 711;
constexpr uint32_t KM_TAG_ATTESTATION_ID_PRODUCT = KM_BYTES | 712;
constexpr uint32_t KM_TAG_ATTESTATION_ID_SERIAL = KM_BYTES | 713;
constexpr uint32_t KM_TAG_ATTESTATION_ID_IMEI = KM_BYTES | 714;
constexpr uint32_t KM_TAG_ATTESTATION_ID_MEID = KM_BYTES | 715;
constexpr uint32_t KM_TAG_ATTESTATION_ID_MANUFACTURER = KM_BYTES | 716;
constexpr uint32_t KM_TAG_ATTESTATION_ID_MODEL = KM_BYTES | 717;
constexpr uint32_t KM_TAG_ATTESTATION_ID_SECOND_IMEI = KM_BYTES | 723;
constexpr uint32_t KM_TAG_ASSOCIATED_DATA = KM_BYTES | 1000;
constexpr uint32_t KM_TAG_NONCE = KM_BYTES | 1001;
constexpr uint32_t KM_TAG_MAC_LENGTH = KM_UINT | 1003;

// Keymaster enums
constexpr uint32_t KM_ALGORITHM_RSA = 1;
constexpr uint32_t KM_ALGORITHM_EC = 3;
constexpr uint32_t KM_ALGORITHM_VALUE = 4; // private-blob-store value record
constexpr uint32_t KM_ALGORITHM_AES = 32;
constexpr uint32_t KM_ALGORITHM_HMAC = 128;

constexpr uint32_t KM_MODE_ECB = 1;
constexpr uint32_t KM_MODE_CBC = 2;
constexpr uint32_t KM_MODE_CTR = 3;
constexpr uint32_t KM_MODE_GCM = 32;

constexpr uint32_t KM_PAD_NONE = 1;
constexpr uint32_t KM_PAD_RSA_OAEP = 2;
constexpr uint32_t KM_PAD_RSA_PSS = 3;
constexpr uint32_t KM_PAD_RSA_PKCS1_1_5_ENCRYPT = 4;
constexpr uint32_t KM_PAD_RSA_PKCS1_1_5_SIGN = 5;
constexpr uint32_t KM_PAD_PKCS7 = 64;

constexpr uint32_t KM_DIGEST_NONE = 0;
constexpr uint32_t KM_DIGEST_MD5 = 1;
constexpr uint32_t KM_DIGEST_SHA1 = 2;
constexpr uint32_t KM_DIGEST_SHA_2_224 = 3;
constexpr uint32_t KM_DIGEST_SHA_2_256 = 4;
constexpr uint32_t KM_DIGEST_SHA_2_384 = 5;
constexpr uint32_t KM_DIGEST_SHA_2_512 = 6;

constexpr uint32_t KM_ORIGIN_GENERATED = 0;
constexpr uint32_t KM_ORIGIN_IMPORTED = 2;

constexpr uint32_t KM_PURPOSE_ENCRYPT = 0;
constexpr uint32_t KM_PURPOSE_DECRYPT = 1;
constexpr uint32_t KM_PURPOSE_SIGN = 2;
constexpr uint32_t KM_PURPOSE_VERIFY = 3;

constexpr uint32_t KM_KEY_FORMAT_X509 = 0;
constexpr uint32_t KM_KEY_FORMAT_PKCS8 = 1;
constexpr uint32_t KM_KEY_FORMAT_RAW = 3;

// Keymaster errors (negative ints returned directly by API 28 IKeystoreService)
constexpr int32_t KM_ERROR_UNSUPPORTED_PURPOSE = -2;
constexpr int32_t KM_ERROR_INCOMPATIBLE_PURPOSE = -3;
constexpr int32_t KM_ERROR_UNSUPPORTED_ALGORITHM = -4;
constexpr int32_t KM_ERROR_UNSUPPORTED_KEY_SIZE = -6;
constexpr int32_t KM_ERROR_UNSUPPORTED_BLOCK_MODE = -7;
constexpr int32_t KM_ERROR_INCOMPATIBLE_BLOCK_MODE = -8;
constexpr int32_t KM_ERROR_UNSUPPORTED_MAC_LENGTH = -9;
constexpr int32_t KM_ERROR_UNSUPPORTED_PADDING_MODE = -10;
constexpr int32_t KM_ERROR_INCOMPATIBLE_PADDING_MODE = -11;
constexpr int32_t KM_ERROR_UNSUPPORTED_DIGEST = -12;
constexpr int32_t KM_ERROR_INCOMPATIBLE_DIGEST = -13;
constexpr int32_t KM_ERROR_UNSUPPORTED_KEY_FORMAT = -17;
constexpr int32_t KM_ERROR_INVALID_INPUT_LENGTH = -21;
constexpr int32_t KM_ERROR_KEY_NOT_YET_VALID = -24;
constexpr int32_t KM_ERROR_KEY_EXPIRED = -25;
constexpr int32_t KM_ERROR_INVALID_OPERATION_HANDLE = -28;
constexpr int32_t KM_ERROR_VERIFICATION_FAILED = -30;
constexpr int32_t KM_ERROR_TOO_MANY_OPERATIONS = -31;
constexpr int32_t KM_ERROR_INVALID_KEY_BLOB = -33;
constexpr int32_t KM_ERROR_INVALID_ARGUMENT = -38;
constexpr int32_t KM_ERROR_MISSING_NONCE = -51;
constexpr int32_t KM_ERROR_INVALID_NONCE = -52;
constexpr int32_t KM_ERROR_MISSING_MAC_LENGTH = -53;
constexpr int32_t KM_ERROR_CALLER_NONCE_PROHIBITED = -55;
constexpr int32_t KM_ERROR_INVALID_MAC_LENGTH = -57;
constexpr int32_t KM_ERROR_MISSING_MIN_MAC_LENGTH = -58;
constexpr int32_t KM_ERROR_UNSUPPORTED_MIN_MAC_LENGTH = -59;
constexpr int32_t KM_ERROR_CANNOT_ATTEST_IDS = -66;
constexpr int32_t KM_ERROR_UNIMPLEMENTED = -100;

constexpr uint32_t kKeyBlobMagic = 0x4D4B4453U; // "SDKM"
constexpr size_t kMaxActiveOps = 32;

struct TagParam {
  uint32_t tag = 0;
  int64_t num = 0;
  std::vector<uint8_t> bytes;
};

struct KeyRecord {
  uint32_t algorithm = 0;
  std::vector<uint8_t> material; // PKCS8 DER for RSA/EC, raw key for AES/HMAC
  std::vector<TagParam> sw_enforced;
  ~KeyRecord() { sd_keyblob::wipe_bytes(material.data(), material.size()); }
};

struct ActiveOp {
  int64_t handle = 0;
  uint32_t algorithm = 0;
  uint32_t purpose = 0;
  uint32_t block_mode = 0;
  uint32_t padding = 0;
  uint32_t digest = KM_DIGEST_NONE;
  uint32_t mac_length_bytes = 0;
  bool pruneable = false;
  bool gcm_iv_set = false;
  bool started = false;
  std::vector<uint8_t> key_material;
  std::vector<uint8_t> nonce;
  std::vector<uint8_t> aad;
  std::vector<uint8_t> buffered; // used for RSA / GCM decrypt tag buffering / raw ECDSA

  EVP_CIPHER_CTX *cipher_ctx = nullptr;
  EVP_MD_CTX *md_ctx = nullptr;
  EVP_PKEY *pkey = nullptr;
  EVP_MAC *hmac_alg = nullptr;
  EVP_MAC_CTX *hmac_ctx = nullptr;

  ~ActiveOp() {
    if (cipher_ctx) EVP_CIPHER_CTX_free(cipher_ctx);
    if (md_ctx) EVP_MD_CTX_free(md_ctx);
    if (pkey) EVP_PKEY_free(pkey);
    if (hmac_ctx) EVP_MAC_CTX_free(hmac_ctx);
    if (hmac_alg) EVP_MAC_free(hmac_alg);
    sd_keyblob::wipe_bytes(key_material.data(), key_material.size());
    sd_keyblob::wipe_bytes(buffered.data(), buffered.size());
  }
};

std::mutex g_mu;
std::unique_ptr<sd_keyblob::Store> g_store;
uid_t g_uid = 0;
std::atomic<int64_t> g_next_handle{1};
std::unordered_map<int64_t, std::unique_ptr<ActiveOp>> g_ops;
std::deque<int64_t> g_op_order;

static int64_t now_epoch_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

static bool has_tag(const std::vector<TagParam> &params, uint32_t tag) {
  for (const auto &p : params) {
    if (p.tag == tag) return true;
  }
  return false;
}

static bool has_enum_val(const std::vector<TagParam> &params, uint32_t tag, uint32_t val) {
  for (const auto &p : params) {
    if (p.tag == tag && static_cast<uint32_t>(p.num) == val) return true;
  }
  return false;
}

static bool get_first_num(const std::vector<TagParam> &params, uint32_t tag, int64_t *out) {
  for (const auto &p : params) {
    if (p.tag == tag) {
      *out = p.num;
      return true;
    }
  }
  return false;
}

static bool get_first_bytes(const std::vector<TagParam> &params, uint32_t tag,
                            std::vector<uint8_t> *out) {
  for (const auto &p : params) {
    if (p.tag == tag) {
      *out = p.bytes;
      return true;
    }
  }
  return false;
}

static const EVP_MD *evp_md_for(uint32_t km_digest) {
  switch (km_digest) {
    case KM_DIGEST_MD5: return EVP_md5();
    case KM_DIGEST_SHA1: return EVP_sha1();
    case KM_DIGEST_SHA_2_224: return EVP_sha224();
    case KM_DIGEST_SHA_2_256: return EVP_sha256();
    case KM_DIGEST_SHA_2_384: return EVP_sha384();
    case KM_DIGEST_SHA_2_512: return EVP_sha512();
    default: return nullptr;
  }
}

static const char *hmac_md_name(uint32_t km_digest) {
  switch (km_digest) {
    case KM_DIGEST_MD5: return "MD5";
    case KM_DIGEST_SHA1: return "SHA1";
    case KM_DIGEST_SHA_2_224: return "SHA224";
    case KM_DIGEST_SHA_2_256: return "SHA256";
    case KM_DIGEST_SHA_2_384: return "SHA384";
    case KM_DIGEST_SHA_2_512: return "SHA512";
    default: return nullptr;
  }
}

static uint32_t digest_size_bytes(uint32_t km_digest) {
  switch (km_digest) {
    case KM_DIGEST_MD5: return 16;
    case KM_DIGEST_SHA1: return 20;
    case KM_DIGEST_SHA_2_224: return 28;
    case KM_DIGEST_SHA_2_256: return 32;
    case KM_DIGEST_SHA_2_384: return 48;
    case KM_DIGEST_SHA_2_512: return 64;
    default: return 0;
  }
}

static const EVP_CIPHER *aes_cipher_for(size_t key_bytes, uint32_t mode) {
  if (mode == KM_MODE_GCM) {
    if (key_bytes == 16) return EVP_aes_128_gcm();
    if (key_bytes == 24) return EVP_aes_192_gcm();
    if (key_bytes == 32) return EVP_aes_256_gcm();
  } else if (mode == KM_MODE_CBC) {
    if (key_bytes == 16) return EVP_aes_128_cbc();
    if (key_bytes == 24) return EVP_aes_192_cbc();
    if (key_bytes == 32) return EVP_aes_256_cbc();
  } else if (mode == KM_MODE_CTR) {
    if (key_bytes == 16) return EVP_aes_128_ctr();
    if (key_bytes == 24) return EVP_aes_192_ctr();
    if (key_bytes == 32) return EVP_aes_256_ctr();
  } else if (mode == KM_MODE_ECB) {
    if (key_bytes == 16) return EVP_aes_128_ecb();
    if (key_bytes == 24) return EVP_aes_192_ecb();
    if (key_bytes == 32) return EVP_aes_256_ecb();
  }
  return nullptr;
}

static int ec_nid_for_bits(uint32_t bits) {
  switch (bits) {
    case 224: return NID_secp224r1;
    case 256: return NID_X9_62_prime256v1;
    case 384: return NID_secp384r1;
    case 521: return NID_secp521r1;
    default: return NID_undef;
  }
}

static void append_u32(std::vector<uint8_t> &out, uint32_t v) {
  uint8_t b[4];
  memcpy(b, &v, 4);
  out.insert(out.end(), b, b + 4);
}
static void append_i64(std::vector<uint8_t> &out, int64_t v) {
  uint8_t b[8];
  memcpy(b, &v, 8);
  out.insert(out.end(), b, b + 8);
}
static bool read_u32(const std::vector<uint8_t> &in, size_t &off, uint32_t *v) {
  if (off + 4 > in.size()) return false;
  memcpy(v, in.data() + off, 4);
  off += 4;
  return true;
}
static bool read_i64(const std::vector<uint8_t> &in, size_t &off, int64_t *v) {
  if (off + 8 > in.size()) return false;
  memcpy(v, in.data() + off, 8);
  off += 8;
  return true;
}

static std::vector<uint8_t> serialize_key_record(const KeyRecord &rec) {
  std::vector<uint8_t> out;
  append_u32(out, kKeyBlobMagic);
  append_u32(out, 1); // version
  append_u32(out, rec.algorithm);
  append_u32(out, static_cast<uint32_t>(rec.material.size()));
  out.insert(out.end(), rec.material.begin(), rec.material.end());
  append_u32(out, static_cast<uint32_t>(rec.sw_enforced.size()));
  for (const auto &t : rec.sw_enforced) {
    append_u32(out, t.tag);
    append_i64(out, t.num);
    append_u32(out, static_cast<uint32_t>(t.bytes.size()));
    out.insert(out.end(), t.bytes.begin(), t.bytes.end());
  }
  return out;
}

static bool deserialize_key_record(const std::vector<uint8_t> &in, KeyRecord *rec) {
  size_t off = 0;
  uint32_t magic = 0, ver = 0, alg = 0, mat_len = 0, tag_count = 0;
  if (!read_u32(in, off, &magic) || magic != kKeyBlobMagic) return false;
  if (!read_u32(in, off, &ver) || ver != 1) return false;
  if (!read_u32(in, off, &alg)) return false;
  if (!read_u32(in, off, &mat_len) || off + mat_len > in.size()) return false;
  rec->algorithm = alg;
  rec->material.assign(in.begin() + static_cast<ptrdiff_t>(off),
                       in.begin() + static_cast<ptrdiff_t>(off + mat_len));
  off += mat_len;
  if (!read_u32(in, off, &tag_count) || tag_count > 512) return false;
  rec->sw_enforced.clear();
  rec->sw_enforced.reserve(tag_count);
  for (uint32_t i = 0; i < tag_count; ++i) {
    TagParam tp;
    uint32_t blen = 0;
    if (!read_u32(in, off, &tp.tag)) return false;
    if (!read_i64(in, off, &tp.num)) return false;
    if (!read_u32(in, off, &blen) || off + blen > in.size()) return false;
    tp.bytes.assign(in.begin() + static_cast<ptrdiff_t>(off),
                    in.begin() + static_cast<ptrdiff_t>(off + blen));
    off += blen;
    rec->sw_enforced.push_back(std::move(tp));
  }
  return off == in.size();
}

static std::string jstr_to_std(JNIEnv *env, jstring s) {
  if (!s) return {};
  const char *p = env->GetStringUTFChars(s, nullptr);
  if (!p) return {};
  std::string out(p);
  env->ReleaseStringUTFChars(s, p);
  return out;
}

static std::vector<uint8_t> jbytes_to_vec(JNIEnv *env, jbyteArray arr) {
  if (!arr) return {};
  jsize n = env->GetArrayLength(arr);
  if (n <= 0) return {};
  std::vector<uint8_t> out(static_cast<size_t>(n));
  env->GetByteArrayRegion(arr, 0, n, reinterpret_cast<jbyte *>(out.data()));
  return out;
}

static jbyteArray vec_to_jbytes(JNIEnv *env, const std::vector<uint8_t> &v) {
  jbyteArray arr = env->NewByteArray(static_cast<jsize>(v.size()));
  if (!arr) return nullptr;
  if (!v.empty()) {
    env->SetByteArrayRegion(arr, 0, static_cast<jsize>(v.size()),
                            reinterpret_cast<const jbyte *>(v.data()));
  }
  return arr;
}

static std::vector<TagParam> parse_tag_arrays(JNIEnv *env, jintArray jtags, jlongArray jnums,
                                              jobjectArray jblobs) {
  std::vector<TagParam> out;
  if (!jtags) return out;
  jsize n = env->GetArrayLength(jtags);
  if (n <= 0) return out;
  std::vector<jint> tags(static_cast<size_t>(n));
  std::vector<jlong> nums(static_cast<size_t>(n), 0);
  env->GetIntArrayRegion(jtags, 0, n, tags.data());
  if (jnums && env->GetArrayLength(jnums) == n) {
    env->GetLongArrayRegion(jnums, 0, n, nums.data());
  }
  out.reserve(static_cast<size_t>(n));
  for (jsize i = 0; i < n; ++i) {
    TagParam tp;
    tp.tag = static_cast<uint32_t>(tags[static_cast<size_t>(i)]);
    tp.num = static_cast<int64_t>(nums[static_cast<size_t>(i)]);
    if (jblobs && i < env->GetArrayLength(jblobs)) {
      jobject elem = env->GetObjectArrayElement(jblobs, i);
      if (elem) {
        tp.bytes = jbytes_to_vec(env, static_cast<jbyteArray>(elem));
        env->DeleteLocalRef(elem);
      }
    }
    out.push_back(std::move(tp));
  }
  return out;
}

// Packs tags into a single byte[] wire format for fast JNI return:
// [u32 count] followed by count * ([u32 tag][i64 num][u32 blen][bytes])
static jbyteArray pack_tags_jbytes(JNIEnv *env, const std::vector<TagParam> &params) {
  std::vector<uint8_t> buf;
  append_u32(buf, static_cast<uint32_t>(params.size()));
  for (const auto &t : params) {
    append_u32(buf, t.tag);
    append_i64(buf, t.num);
    append_u32(buf, static_cast<uint32_t>(t.bytes.size()));
    buf.insert(buf.end(), t.bytes.begin(), t.bytes.end());
  }
  return vec_to_jbytes(env, buf);
}

static jbyteArray pack_op_result(JNIEnv *env, int32_t rc, int64_t handle, int32_t consumed,
                                 const std::vector<uint8_t> &output,
                                 const std::vector<TagParam> &out_params) {
  std::vector<uint8_t> buf;
  append_u32(buf, static_cast<uint32_t>(rc));
  append_i64(buf, handle);
  append_u32(buf, static_cast<uint32_t>(consumed));
  append_u32(buf, static_cast<uint32_t>(output.size()));
  buf.insert(buf.end(), output.begin(), output.end());
  append_u32(buf, static_cast<uint32_t>(out_params.size()));
  for (const auto &t : out_params) {
    append_u32(buf, t.tag);
    append_i64(buf, t.num);
    append_u32(buf, static_cast<uint32_t>(t.bytes.size()));
    buf.insert(buf.end(), t.bytes.begin(), t.bytes.end());
  }
  return vec_to_jbytes(env, buf);
}

static bool pkey_to_pkcs8(EVP_PKEY *pkey, std::vector<uint8_t> *out) {
  PKCS8_PRIV_KEY_INFO *p8 = EVP_PKEY2PKCS8(pkey);
  if (!p8) return false;
  int len = i2d_PKCS8_PRIV_KEY_INFO(p8, nullptr);
  if (len <= 0) {
    PKCS8_PRIV_KEY_INFO_free(p8);
    return false;
  }
  out->resize(static_cast<size_t>(len));
  unsigned char *p = out->data();
  int written = i2d_PKCS8_PRIV_KEY_INFO(p8, &p);
  PKCS8_PRIV_KEY_INFO_free(p8);
  return written == len;
}

static EVP_PKEY *pkcs8_to_pkey(const std::vector<uint8_t> &der) {
  if (der.empty()) return nullptr;
  const unsigned char *p = der.data();
  return d2i_AutoPrivateKey(nullptr, &p, static_cast<long>(der.size()));
}

static bool pkey_to_x509_spki(EVP_PKEY *pkey, std::vector<uint8_t> *out) {
  int len = i2d_PUBKEY(pkey, nullptr);
  if (len <= 0) return false;
  out->resize(static_cast<size_t>(len));
  unsigned char *p = out->data();
  return i2d_PUBKEY(pkey, &p) == len;
}

static int32_t authorize_key_dates_and_purpose(const KeyRecord &rec, uint32_t purpose,
                                               const std::vector<TagParam> &op_params) {
  if (purpose != KM_PURPOSE_ENCRYPT && purpose != KM_PURPOSE_DECRYPT &&
      purpose != KM_PURPOSE_SIGN && purpose != KM_PURPOSE_VERIFY) {
    return KM_ERROR_UNSUPPORTED_PURPOSE;
  }
  if (!has_enum_val(rec.sw_enforced, KM_TAG_PURPOSE, purpose)) {
    return KM_ERROR_INCOMPATIBLE_PURPOSE;
  }
  int64_t now_ms = now_epoch_ms();
  int64_t active_ms = 0;
  if (get_first_num(rec.sw_enforced, KM_TAG_ACTIVE_DATETIME, &active_ms) && now_ms < active_ms) {
    return KM_ERROR_KEY_NOT_YET_VALID;
  }
  int64_t exp_ms = 0;
  if ((purpose == KM_PURPOSE_ENCRYPT || purpose == KM_PURPOSE_SIGN) &&
      get_first_num(rec.sw_enforced, KM_TAG_ORIGINATION_EXPIRE_DATETIME, &exp_ms) &&
      now_ms > exp_ms) {
    return KM_ERROR_KEY_EXPIRED;
  }
  if ((purpose == KM_PURPOSE_DECRYPT || purpose == KM_PURPOSE_VERIFY) &&
      get_first_num(rec.sw_enforced, KM_TAG_USAGE_EXPIRE_DATETIME, &exp_ms) &&
      now_ms > exp_ms) {
    return KM_ERROR_KEY_EXPIRED;
  }
  if (purpose == KM_PURPOSE_ENCRYPT && has_tag(op_params, KM_TAG_NONCE) &&
      !has_tag(rec.sw_enforced, KM_TAG_CALLER_NONCE)) {
    return KM_ERROR_CALLER_NONCE_PROHIBITED;
  }
  return 0;
}

static void prune_ops_locked() {
  while (g_ops.size() >= kMaxActiveOps) {
    bool pruned = false;
    for (auto it = g_op_order.begin(); it != g_op_order.end(); ++it) {
      auto map_it = g_ops.find(*it);
      if (map_it == g_ops.end()) {
        g_op_order.erase(it);
        pruned = true;
        break;
      }
      if (map_it->second->pruneable) {
        g_ops.erase(map_it);
        g_op_order.erase(it);
        pruned = true;
        break;
      }
    }
    if (!pruned) break;
  }
}

static int32_t save_key_record_locked(const std::string &alias, const KeyRecord &rec) {
  if (!g_store) return KS_SYSTEM_ERROR;
  // Android Keystore overwrites an existing alias on generateKey/importKey.
  try {
    g_store->erase(g_uid, alias);
  } catch (const sd_keyblob::Missing &) {
  } catch (...) {
  }
  try {
    auto packed = serialize_key_record(rec);
    g_store->create(g_uid, alias, rec.algorithm, packed, false);
    sd_keyblob::wipe_bytes(packed.data(), packed.size());
    return KS_NO_ERROR;
  } catch (const sd_keyblob::Denied &) {
    return KS_PERMISSION_DENIED;
  } catch (...) {
    return KS_SYSTEM_ERROR;
  }
}

static int32_t load_key_record_locked(const std::string &alias, KeyRecord *rec) {
  if (!g_store) return KS_SYSTEM_ERROR;
  try {
    auto blob = g_store->read(g_uid, alias);
    if (blob.algorithm == KM_ALGORITHM_VALUE) return KM_ERROR_INVALID_KEY_BLOB;
    if (!deserialize_key_record(blob.data, rec)) return KS_VALUE_CORRUPTED;
    return KS_NO_ERROR;
  } catch (const sd_keyblob::Missing &) {
    return KS_KEY_NOT_FOUND;
  } catch (const sd_keyblob::Denied &) {
    return KS_PERMISSION_DENIED;
  } catch (...) {
    return KS_VALUE_CORRUPTED;
  }
}

static void add_base_chars(std::vector<TagParam> &chars, const std::vector<TagParam> &req,
                           uint32_t alg, uint32_t key_bits, uint32_t origin) {
  // Copy requested authorization tags cleanly.
  for (const auto &t : req) {
    if (t.tag == KM_TAG_ALGORITHM || t.tag == KM_TAG_KEY_SIZE ||
        t.tag == KM_TAG_ORIGIN || t.tag == KM_TAG_CREATION_DATETIME) {
      continue;
    }
    chars.push_back(t);
  }
  chars.push_back({KM_TAG_ALGORITHM, static_cast<int64_t>(alg), {}});
  chars.push_back({KM_TAG_KEY_SIZE, static_cast<int64_t>(key_bits), {}});
  chars.push_back({KM_TAG_ORIGIN, static_cast<int64_t>(origin), {}});
  chars.push_back({KM_TAG_CREATION_DATETIME, now_epoch_ms(), {}});
  if (!has_tag(chars, KM_TAG_NO_AUTH_REQUIRED)) {
    chars.push_back({KM_TAG_NO_AUTH_REQUIRED, 1, {}});
  }
}

static int32_t configure_rsa_pkey_ctx(EVP_PKEY_CTX *pctx, uint32_t padding, uint32_t digest,
                                      bool is_sign_or_verify) {
  int pad = RSA_NO_PADDING;
  if (padding == KM_PAD_NONE) {
    pad = RSA_NO_PADDING;
  } else if (padding == KM_PAD_RSA_PKCS1_1_5_SIGN || padding == KM_PAD_RSA_PKCS1_1_5_ENCRYPT) {
    pad = RSA_PKCS1_PADDING;
  } else if (padding == KM_PAD_RSA_PSS) {
    if (!is_sign_or_verify) return KM_ERROR_INCOMPATIBLE_PADDING_MODE;
    pad = RSA_PKCS1_PSS_PADDING;
  } else if (padding == KM_PAD_RSA_OAEP) {
    if (is_sign_or_verify) return KM_ERROR_INCOMPATIBLE_PADDING_MODE;
    pad = RSA_PKCS1_OAEP_PADDING;
  } else {
    return KM_ERROR_UNSUPPORTED_PADDING_MODE;
  }
  if (EVP_PKEY_CTX_set_rsa_padding(pctx, pad) <= 0) return KM_ERROR_UNSUPPORTED_PADDING_MODE;
  if (pad == RSA_PKCS1_PSS_PADDING) {
    const EVP_MD *md = evp_md_for(digest);
    if (!md) return KM_ERROR_UNSUPPORTED_DIGEST;
    if (EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST) <= 0) {
      return KM_ERROR_INVALID_ARGUMENT;
    }
    if (EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, md) <= 0) return KM_ERROR_UNSUPPORTED_DIGEST;
  } else if (pad == RSA_PKCS1_OAEP_PADDING) {
    const EVP_MD *md = evp_md_for(digest != KM_DIGEST_NONE ? digest : KM_DIGEST_SHA1);
    if (!md) return KM_ERROR_UNSUPPORTED_DIGEST;
    if (EVP_PKEY_CTX_set_rsa_oaep_md(pctx, md) <= 0) return KM_ERROR_UNSUPPORTED_DIGEST;
    // Keymaster2 / AndroidKeyStore uses SHA-1 for OAEP MGF1 by default.
    if (EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, EVP_sha1()) <= 0) return KM_ERROR_UNSUPPORTED_DIGEST;
  }
  return 0;
}

} // namespace

extern "C" {

JNIEXPORT jint JNICALL Java_SdKeystoreService_nativeInit(JNIEnv *env, jclass, jstring jdir) {
  std::string dir = jstr_to_std(env, jdir);
  if (dir.empty()) return KS_SYSTEM_ERROR;
  std::lock_guard<std::mutex> lock(g_mu);
  if (g_store) return KS_NO_ERROR;
  uid_t uid = getuid();
  if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
    return KS_SYSTEM_ERROR;
  }
  (void)chmod(dir.c_str(), 0700);
  {
    std::string uid_dir = dir + "/uid-" + std::to_string(uid);
    struct stat ust {};
    if (lstat(uid_dir.c_str(), &ust) == 0 && S_ISDIR(ust.st_mode) && ust.st_uid == uid) {
      (void)chmod(uid_dir.c_str(), 0700);
    }
  }
  int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return KS_SYSTEM_ERROR;
  try {
    g_uid = uid;
    std::set<uid_t> allowed{uid};
    std::set<uint32_t> kinds{KM_ALGORITHM_RSA, KM_ALGORITHM_EC, KM_ALGORITHM_VALUE,
                             KM_ALGORITHM_AES, KM_ALGORITHM_HMAC};
    g_store = std::make_unique<sd_keyblob::Store>(fd, uid, std::move(allowed), std::move(kinds));
    close(fd);
    fprintf(stderr, "SDKEYSTORE=ready|backend=openssl3|dir=%s\n", dir.c_str());
    return KS_NO_ERROR;
  } catch (const std::exception &ex) {
    close(fd);
    fprintf(stderr, "SDKEYSTORE=init_failed|error=%s\n", ex.what());
    return KS_SYSTEM_ERROR;
  }
}

JNIEXPORT jint JNICALL Java_SdKeystoreService_nativeAddRngEntropy(JNIEnv *env, jclass,
                                                                  jbyteArray jentropy) {
  auto entropy = jbytes_to_vec(env, jentropy);
  if (!entropy.empty()) {
    RAND_seed(entropy.data(), static_cast<int>(entropy.size()));
    sd_keyblob::wipe_bytes(entropy.data(), entropy.size());
  }
  return KS_NO_ERROR;
}

JNIEXPORT jint JNICALL Java_SdKeystoreService_nativeInsert(JNIEnv *env, jclass, jstring jalias,
                                                           jbyteArray jval) {
  std::string alias = jstr_to_std(env, jalias);
  auto val = jbytes_to_vec(env, jval);
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_store || alias.empty()) return KS_SYSTEM_ERROR;
  try {
    g_store->create(g_uid, alias, KM_ALGORITHM_VALUE, val, true);
    return KS_NO_ERROR;
  } catch (const sd_keyblob::Denied &) {
    // Existing entry was a cryptographic key; replace only after erasing? No: reject or replace.
    return KS_PERMISSION_DENIED;
  } catch (...) {
    return KS_SYSTEM_ERROR;
  }
}

JNIEXPORT jbyteArray JNICALL Java_SdKeystoreService_nativeGet(JNIEnv *env, jclass, jstring jalias) {
  std::string alias = jstr_to_std(env, jalias);
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_store || alias.empty()) return nullptr;
  try {
    auto blob = g_store->read(g_uid, alias);
    if (blob.algorithm != KM_ALGORITHM_VALUE) return nullptr;
    return vec_to_jbytes(env, blob.data);
  } catch (...) {
    return nullptr;
  }
}

JNIEXPORT jint JNICALL Java_SdKeystoreService_nativeDel(JNIEnv *env, jclass, jstring jalias) {
  std::string alias = jstr_to_std(env, jalias);
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_store || alias.empty()) return KS_SYSTEM_ERROR;
  try {
    g_store->erase(g_uid, alias);
    return KS_NO_ERROR;
  } catch (const sd_keyblob::Missing &) {
    return KS_KEY_NOT_FOUND;
  } catch (...) {
    return KS_SYSTEM_ERROR;
  }
}

JNIEXPORT jint JNICALL Java_SdKeystoreService_nativeExist(JNIEnv *env, jclass, jstring jalias) {
  std::string alias = jstr_to_std(env, jalias);
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_store || alias.empty()) return KS_KEY_NOT_FOUND;
  try {
    (void)g_store->modification_time(g_uid, alias);
    return KS_NO_ERROR;
  } catch (const sd_keyblob::Missing &) {
    return KS_KEY_NOT_FOUND;
  } catch (...) {
    return KS_SYSTEM_ERROR;
  }
}

JNIEXPORT jlong JNICALL Java_SdKeystoreService_nativeGetMtime(JNIEnv *env, jclass, jstring jalias) {
  std::string alias = jstr_to_std(env, jalias);
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_store || alias.empty()) return -1;
  try {
    return static_cast<jlong>(g_store->modification_time(g_uid, alias));
  } catch (...) {
    return -1;
  }
}

JNIEXPORT jobjectArray JNICALL Java_SdKeystoreService_nativeList(JNIEnv *env, jclass,
                                                                 jstring jprefix) {
  std::string prefix = jstr_to_std(env, jprefix);
  std::vector<std::string> items;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_store) {
      try {
        items = g_store->list(g_uid, prefix);
      } catch (...) {
      }
    }
  }
  jclass str_cls = env->FindClass("java/lang/String");
  jobjectArray out = env->NewObjectArray(static_cast<jsize>(items.size()), str_cls, nullptr);
  if (!out) return nullptr;
  for (size_t i = 0; i < items.size(); ++i) {
    std::string suffix = items[i].size() >= prefix.size() ? items[i].substr(prefix.size()) : items[i];
    jstring js = env->NewStringUTF(suffix.c_str());
    env->SetObjectArrayElement(out, static_cast<jsize>(i), js);
    env->DeleteLocalRef(js);
  }
  return out;
}

JNIEXPORT jint JNICALL Java_SdKeystoreService_nativeClearUid(JNIEnv *, jclass) {
  std::lock_guard<std::mutex> lock(g_mu);
  g_ops.clear();
  g_op_order.clear();
  if (!g_store) return KS_NO_ERROR;
  try {
    auto all = g_store->list(g_uid, "");
    for (const auto &alias : all) {
      try {
        g_store->erase(g_uid, alias);
      } catch (...) {
      }
    }
    return KS_NO_ERROR;
  } catch (...) {
    return KS_SYSTEM_ERROR;
  }
}

JNIEXPORT jint JNICALL Java_SdKeystoreService_nativeIsEmpty(JNIEnv *, jclass) {
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_store) return 1;
  try {
    return g_store->list(g_uid, "").empty() ? 1 : 0;
  } catch (...) {
    return 1;
  }
}

JNIEXPORT jbyteArray JNICALL Java_SdKeystoreService_nativeGenerateKey(
    JNIEnv *env, jclass, jstring jalias, jintArray jtags, jlongArray jnums, jobjectArray jblobs,
    jbyteArray jentropy, jintArray jrc_out) {
  auto set_rc = [&](int32_t rc) {
    if (jrc_out && env->GetArrayLength(jrc_out) >= 1) {
      jint v = rc;
      env->SetIntArrayRegion(jrc_out, 0, 1, &v);
    }
  };
  std::string alias = jstr_to_std(env, jalias);
  auto req = parse_tag_arrays(env, jtags, jnums, jblobs);
  auto entropy = jbytes_to_vec(env, jentropy);
  if (!entropy.empty()) {
    RAND_seed(entropy.data(), static_cast<int>(entropy.size()));
    sd_keyblob::wipe_bytes(entropy.data(), entropy.size());
  }

  int64_t alg_v = -1, size_v = -1;
  if (!get_first_num(req, KM_TAG_ALGORITHM, &alg_v)) {
    set_rc(KM_ERROR_UNSUPPORTED_ALGORITHM);
    return nullptr;
  }
  uint32_t alg = static_cast<uint32_t>(alg_v);
  KeyRecord rec;
  rec.algorithm = alg;
  uint32_t key_bits = 0;

  if (alg == KM_ALGORITHM_AES) {
    if (!get_first_num(req, KM_TAG_KEY_SIZE, &size_v)) size_v = 256;
    if (size_v != 128 && size_v != 192 && size_v != 256) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_SIZE);
      return nullptr;
    }
    key_bits = static_cast<uint32_t>(size_v);
    rec.material.resize(key_bits / 8);
    if (RAND_bytes(rec.material.data(), static_cast<int>(rec.material.size())) != 1) {
      set_rc(KS_SYSTEM_ERROR);
      return nullptr;
    }
    if (has_enum_val(req, KM_TAG_BLOCK_MODE, KM_MODE_GCM)) {
      int64_t min_mac = 0;
      if (!get_first_num(req, KM_TAG_MIN_MAC_LENGTH, &min_mac)) {
        set_rc(KM_ERROR_MISSING_MIN_MAC_LENGTH);
        return nullptr;
      }
      if (min_mac < 96 || min_mac > 128 || (min_mac % 8) != 0) {
        set_rc(KM_ERROR_UNSUPPORTED_MIN_MAC_LENGTH);
        return nullptr;
      }
    }
  } else if (alg == KM_ALGORITHM_HMAC) {
    if (!get_first_num(req, KM_TAG_KEY_SIZE, &size_v)) size_v = 256;
    if (size_v < 64 || size_v > 1024 || (size_v % 8) != 0) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_SIZE);
      return nullptr;
    }
    int64_t min_mac = 0;
    if (!get_first_num(req, KM_TAG_MIN_MAC_LENGTH, &min_mac)) {
      set_rc(KM_ERROR_MISSING_MIN_MAC_LENGTH);
      return nullptr;
    }
    if (min_mac < 64 || (min_mac % 8) != 0) {
      set_rc(KM_ERROR_UNSUPPORTED_MIN_MAC_LENGTH);
      return nullptr;
    }
    key_bits = static_cast<uint32_t>(size_v);
    rec.material.resize(key_bits / 8);
    if (RAND_bytes(rec.material.data(), static_cast<int>(rec.material.size())) != 1) {
      set_rc(KS_SYSTEM_ERROR);
      return nullptr;
    }
  } else if (alg == KM_ALGORITHM_RSA) {
    if (!get_first_num(req, KM_TAG_KEY_SIZE, &size_v)) size_v = 2048;
    if (size_v != 1024 && size_v != 2048 && size_v != 3072 && size_v != 4096) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_SIZE);
      return nullptr;
    }
    int64_t pub_exp = 65537;
    (void)get_first_num(req, KM_TAG_RSA_PUBLIC_EXPONENT, &pub_exp);
    if (pub_exp < 3 || (pub_exp & 1) == 0) pub_exp = 65537;
    key_bits = static_cast<uint32_t>(size_v);

    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    EVP_PKEY *pkey = nullptr;
    BIGNUM *e_bn = BN_new();
    bool ok = kctx && e_bn && BN_set_word(e_bn, static_cast<BN_ULONG>(pub_exp)) == 1 &&
              EVP_PKEY_keygen_init(kctx) > 0 &&
              EVP_PKEY_CTX_set_rsa_keygen_bits(kctx, static_cast<int>(key_bits)) > 0 &&
              EVP_PKEY_CTX_set1_rsa_keygen_pubexp(kctx, e_bn) > 0 &&
              EVP_PKEY_keygen(kctx, &pkey) > 0 && pkey &&
              pkey_to_pkcs8(pkey, &rec.material);
    if (e_bn) BN_free(e_bn);
    if (pkey) EVP_PKEY_free(pkey);
    if (kctx) EVP_PKEY_CTX_free(kctx);
    if (!ok) {
      set_rc(KS_SYSTEM_ERROR);
      return nullptr;
    }
    if (!has_tag(req, KM_TAG_RSA_PUBLIC_EXPONENT)) {
      rec.sw_enforced.push_back({KM_TAG_RSA_PUBLIC_EXPONENT, pub_exp, {}});
    }
  } else if (alg == KM_ALGORITHM_EC) {
    if (!get_first_num(req, KM_TAG_KEY_SIZE, &size_v)) size_v = 256;
    int nid = ec_nid_for_bits(static_cast<uint32_t>(size_v));
    if (nid == NID_undef) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_SIZE);
      return nullptr;
    }
    key_bits = static_cast<uint32_t>(size_v);
    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    EVP_PKEY *pkey = nullptr;
    bool ok = kctx && EVP_PKEY_keygen_init(kctx) > 0 &&
              EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, nid) > 0 &&
              EVP_PKEY_keygen(kctx, &pkey) > 0 && pkey &&
              pkey_to_pkcs8(pkey, &rec.material);
    if (pkey) EVP_PKEY_free(pkey);
    if (kctx) EVP_PKEY_CTX_free(kctx);
    if (!ok) {
      set_rc(KS_SYSTEM_ERROR);
      return nullptr;
    }
  } else {
    set_rc(KM_ERROR_UNSUPPORTED_ALGORITHM);
    return nullptr;
  }

  add_base_chars(rec.sw_enforced, req, alg, key_bits, KM_ORIGIN_GENERATED);
  std::lock_guard<std::mutex> lock(g_mu);
  int32_t rc = save_key_record_locked(alias, rec);
  set_rc(rc);
  return rc == KS_NO_ERROR ? pack_tags_jbytes(env, rec.sw_enforced) : nullptr;
}

JNIEXPORT jbyteArray JNICALL Java_SdKeystoreService_nativeImportKey(
    JNIEnv *env, jclass, jstring jalias, jintArray jtags, jlongArray jnums, jobjectArray jblobs,
    jint format, jbyteArray jdata, jintArray jrc_out) {
  auto set_rc = [&](int32_t rc) {
    if (jrc_out && env->GetArrayLength(jrc_out) >= 1) {
      jint v = rc;
      env->SetIntArrayRegion(jrc_out, 0, 1, &v);
    }
  };
  std::string alias = jstr_to_std(env, jalias);
  auto req = parse_tag_arrays(env, jtags, jnums, jblobs);
  auto data = jbytes_to_vec(env, jdata);
  if (data.empty()) {
    set_rc(KM_ERROR_INVALID_ARGUMENT);
    return nullptr;
  }
  int64_t alg_v = -1;
  if (!get_first_num(req, KM_TAG_ALGORITHM, &alg_v)) {
    set_rc(KM_ERROR_UNSUPPORTED_ALGORITHM);
    return nullptr;
  }
  uint32_t alg = static_cast<uint32_t>(alg_v);
  KeyRecord rec;
  rec.algorithm = alg;
  uint32_t key_bits = 0;

  if (alg == KM_ALGORITHM_AES) {
    if (static_cast<uint32_t>(format) != KM_KEY_FORMAT_RAW) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_FORMAT);
      return nullptr;
    }
    if (data.size() != 16 && data.size() != 24 && data.size() != 32) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_SIZE);
      return nullptr;
    }
    key_bits = static_cast<uint32_t>(data.size() * 8);
    rec.material = std::move(data);
  } else if (alg == KM_ALGORITHM_HMAC) {
    if (static_cast<uint32_t>(format) != KM_KEY_FORMAT_RAW) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_FORMAT);
      return nullptr;
    }
    if (data.size() < 8 || data.size() > 128) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_SIZE);
      return nullptr;
    }
    key_bits = static_cast<uint32_t>(data.size() * 8);
    rec.material = std::move(data);
  } else if (alg == KM_ALGORITHM_RSA || alg == KM_ALGORITHM_EC) {
    if (static_cast<uint32_t>(format) != KM_KEY_FORMAT_PKCS8) {
      set_rc(KM_ERROR_UNSUPPORTED_KEY_FORMAT);
      return nullptr;
    }
    EVP_PKEY *pkey = pkcs8_to_pkey(data);
    if (!pkey) {
      set_rc(KM_ERROR_INVALID_ARGUMENT);
      return nullptr;
    }
    int base_id = EVP_PKEY_get_base_id(pkey);
    bool match = (alg == KM_ALGORITHM_RSA && base_id == EVP_PKEY_RSA) ||
                 (alg == KM_ALGORITHM_EC && base_id == EVP_PKEY_EC);
    if (!match) {
      EVP_PKEY_free(pkey);
      set_rc(KM_ERROR_INVALID_ARGUMENT);
      return nullptr;
    }
    key_bits = static_cast<uint32_t>(EVP_PKEY_get_bits(pkey));
    bool ok = pkey_to_pkcs8(pkey, &rec.material);
    EVP_PKEY_free(pkey);
    if (!ok) {
      set_rc(KS_SYSTEM_ERROR);
      return nullptr;
    }
  } else {
    set_rc(KM_ERROR_UNSUPPORTED_ALGORITHM);
    return nullptr;
  }

  add_base_chars(rec.sw_enforced, req, alg, key_bits, KM_ORIGIN_IMPORTED);
  std::lock_guard<std::mutex> lock(g_mu);
  int32_t rc = save_key_record_locked(alias, rec);
  set_rc(rc);
  return rc == KS_NO_ERROR ? pack_tags_jbytes(env, rec.sw_enforced) : nullptr;
}

JNIEXPORT jbyteArray JNICALL Java_SdKeystoreService_nativeGetKeyCharacteristics(
    JNIEnv *env, jclass, jstring jalias, jintArray jrc_out) {
  auto set_rc = [&](int32_t rc) {
    if (jrc_out && env->GetArrayLength(jrc_out) >= 1) {
      jint v = rc;
      env->SetIntArrayRegion(jrc_out, 0, 1, &v);
    }
  };
  std::string alias = jstr_to_std(env, jalias);
  std::lock_guard<std::mutex> lock(g_mu);
  KeyRecord rec;
  int32_t rc = load_key_record_locked(alias, &rec);
  set_rc(rc);
  return rc == KS_NO_ERROR ? pack_tags_jbytes(env, rec.sw_enforced) : nullptr;
}

JNIEXPORT jbyteArray JNICALL Java_SdKeystoreService_nativeExportKey(
    JNIEnv *env, jclass, jstring jalias, jint format, jintArray jrc_out) {
  auto set_rc = [&](int32_t rc) {
    if (jrc_out && env->GetArrayLength(jrc_out) >= 1) {
      jint v = rc;
      env->SetIntArrayRegion(jrc_out, 0, 1, &v);
    }
  };
  if (static_cast<uint32_t>(format) != KM_KEY_FORMAT_X509) {
    set_rc(KM_ERROR_UNSUPPORTED_KEY_FORMAT);
    return nullptr;
  }
  std::string alias = jstr_to_std(env, jalias);
  KeyRecord rec;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    int32_t rc = load_key_record_locked(alias, &rec);
    if (rc != KS_NO_ERROR) {
      set_rc(rc);
      return nullptr;
    }
  }
  if (rec.algorithm != KM_ALGORITHM_RSA && rec.algorithm != KM_ALGORITHM_EC) {
    set_rc(KM_ERROR_UNSUPPORTED_ALGORITHM);
    return nullptr;
  }
  EVP_PKEY *pkey = pkcs8_to_pkey(rec.material);
  if (!pkey) {
    set_rc(KM_ERROR_INVALID_KEY_BLOB);
    return nullptr;
  }
  std::vector<uint8_t> spki;
  bool ok = pkey_to_x509_spki(pkey, &spki);
  EVP_PKEY_free(pkey);
  if (!ok) {
    set_rc(KS_SYSTEM_ERROR);
    return nullptr;
  }
  set_rc(KS_NO_ERROR);
  return vec_to_jbytes(env, spki);
}

JNIEXPORT jbyteArray JNICALL Java_SdKeystoreService_nativeBegin(
    JNIEnv *env, jclass, jstring jalias, jint jpurpose, jboolean jpruneable,
    jintArray jtags, jlongArray jnums, jobjectArray jblobs, jbyteArray jentropy) {
  std::string alias = jstr_to_std(env, jalias);
  auto op_params = parse_tag_arrays(env, jtags, jnums, jblobs);
  auto entropy = jbytes_to_vec(env, jentropy);
  if (!entropy.empty()) {
    RAND_seed(entropy.data(), static_cast<int>(entropy.size()));
    sd_keyblob::wipe_bytes(entropy.data(), entropy.size());
  }

  uint32_t purpose = static_cast<uint32_t>(jpurpose);
  std::lock_guard<std::mutex> lock(g_mu);
  KeyRecord rec;
  int32_t rc = load_key_record_locked(alias, &rec);
  if (rc != KS_NO_ERROR) {
    return pack_op_result(env, rc, 0, 0, {}, {});
  }
  int32_t auth_rc = authorize_key_dates_and_purpose(rec, purpose, op_params);
  if (auth_rc != 0) {
    return pack_op_result(env, auth_rc, 0, 0, {}, {});
  }

  auto op = std::make_unique<ActiveOp>();
  op->algorithm = rec.algorithm;
  op->purpose = purpose;
  op->pruneable = (jpruneable == JNI_TRUE);
  op->key_material = rec.material;
  std::vector<TagParam> out_params;

  if (rec.algorithm == KM_ALGORITHM_AES) {
    int64_t mode_v = -1, pad_v = KM_PAD_NONE;
    if (!get_first_num(op_params, KM_TAG_BLOCK_MODE, &mode_v)) {
      if (!get_first_num(rec.sw_enforced, KM_TAG_BLOCK_MODE, &mode_v)) {
        return pack_op_result(env, KM_ERROR_UNSUPPORTED_BLOCK_MODE, 0, 0, {}, {});
      }
    }
    if (!has_enum_val(rec.sw_enforced, KM_TAG_BLOCK_MODE, static_cast<uint32_t>(mode_v))) {
      return pack_op_result(env, KM_ERROR_INCOMPATIBLE_BLOCK_MODE, 0, 0, {}, {});
    }
    if (!get_first_num(op_params, KM_TAG_PADDING, &pad_v)) {
      if (!get_first_num(rec.sw_enforced, KM_TAG_PADDING, &pad_v)) pad_v = KM_PAD_NONE;
    }
    if (has_tag(rec.sw_enforced, KM_TAG_PADDING) &&
        !has_enum_val(rec.sw_enforced, KM_TAG_PADDING, static_cast<uint32_t>(pad_v))) {
      return pack_op_result(env, KM_ERROR_INCOMPATIBLE_PADDING_MODE, 0, 0, {}, {});
    }
    op->block_mode = static_cast<uint32_t>(mode_v);
    op->padding = static_cast<uint32_t>(pad_v);
    const EVP_CIPHER *cipher = aes_cipher_for(rec.material.size(), op->block_mode);
    if (!cipher) return pack_op_result(env, KM_ERROR_UNSUPPORTED_BLOCK_MODE, 0, 0, {}, {});

    size_t iv_len = (op->block_mode == KM_MODE_GCM) ? 12 : (op->block_mode == KM_MODE_ECB ? 0 : 16);
    if (op->block_mode == KM_MODE_GCM) {
      int64_t mac_bits = 128;
      int64_t min_mac_bits = 96;
      (void)get_first_num(rec.sw_enforced, KM_TAG_MIN_MAC_LENGTH, &min_mac_bits);
      if (!get_first_num(op_params, KM_TAG_MAC_LENGTH, &mac_bits)) {
        if (purpose == KM_PURPOSE_ENCRYPT) {
          return pack_op_result(env, KM_ERROR_MISSING_MAC_LENGTH, 0, 0, {}, {});
        }
        mac_bits = 128;
      }
      if (mac_bits < min_mac_bits || mac_bits > 128 || (mac_bits % 8) != 0) {
        return pack_op_result(env, KM_ERROR_INVALID_MAC_LENGTH, 0, 0, {}, {});
      }
      op->mac_length_bytes = static_cast<uint32_t>(mac_bits / 8);
    }

    if (iv_len > 0) {
      std::vector<uint8_t> provided_iv;
      if (get_first_bytes(op_params, KM_TAG_NONCE, &provided_iv)) {
        if (provided_iv.size() != iv_len) {
          return pack_op_result(env, KM_ERROR_INVALID_NONCE, 0, 0, {}, {});
        }
        op->nonce = std::move(provided_iv);
      } else if (purpose == KM_PURPOSE_ENCRYPT) {
        op->nonce.resize(iv_len);
        if (RAND_bytes(op->nonce.data(), static_cast<int>(iv_len)) != 1) {
          return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
        }
        out_params.push_back({KM_TAG_NONCE, 0, op->nonce});
      } else {
        return pack_op_result(env, KM_ERROR_MISSING_NONCE, 0, 0, {}, {});
      }
    }

    op->cipher_ctx = EVP_CIPHER_CTX_new();
    if (!op->cipher_ctx) return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    int enc = (purpose == KM_PURPOSE_ENCRYPT) ? 1 : 0;
    if (EVP_CipherInit_ex(op->cipher_ctx, cipher, nullptr, nullptr, nullptr, enc) != 1) {
      return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    }
    if (op->block_mode == KM_MODE_GCM) {
      if (EVP_CIPHER_CTX_ctrl(op->cipher_ctx, EVP_CTRL_GCM_SET_IVLEN,
                              static_cast<int>(op->nonce.size()), nullptr) != 1) {
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
    }
    if (EVP_CipherInit_ex(op->cipher_ctx, nullptr, nullptr, rec.material.data(),
                          op->nonce.empty() ? nullptr : op->nonce.data(), enc) != 1) {
      return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    }
    if (op->block_mode == KM_MODE_CBC || op->block_mode == KM_MODE_ECB) {
      EVP_CIPHER_CTX_set_padding(op->cipher_ctx, op->padding == KM_PAD_PKCS7 ? 1 : 0);
    }
    std::vector<uint8_t> aad;
    if (op->block_mode == KM_MODE_GCM && get_first_bytes(op_params, KM_TAG_ASSOCIATED_DATA, &aad) &&
        !aad.empty()) {
      int outl = 0;
      if (EVP_CipherUpdate(op->cipher_ctx, nullptr, &outl, aad.data(),
                           static_cast<int>(aad.size())) != 1) {
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
    }
  } else if (rec.algorithm == KM_ALGORITHM_HMAC) {
    int64_t dig_v = -1;
    if (!get_first_num(op_params, KM_TAG_DIGEST, &dig_v)) {
      if (!get_first_num(rec.sw_enforced, KM_TAG_DIGEST, &dig_v)) {
        return pack_op_result(env, KM_ERROR_UNSUPPORTED_DIGEST, 0, 0, {}, {});
      }
    }
    if (!has_enum_val(rec.sw_enforced, KM_TAG_DIGEST, static_cast<uint32_t>(dig_v))) {
      return pack_op_result(env, KM_ERROR_INCOMPATIBLE_DIGEST, 0, 0, {}, {});
    }
    op->digest = static_cast<uint32_t>(dig_v);
    const char *dname = hmac_md_name(op->digest);
    uint32_t full_bytes = digest_size_bytes(op->digest);
    if (!dname || full_bytes == 0) {
      return pack_op_result(env, KM_ERROR_UNSUPPORTED_DIGEST, 0, 0, {}, {});
    }
    int64_t min_mac_bits = 64;
    (void)get_first_num(rec.sw_enforced, KM_TAG_MIN_MAC_LENGTH, &min_mac_bits);
    int64_t mac_bits = static_cast<int64_t>(full_bytes * 8);
    if (purpose == KM_PURPOSE_SIGN) {
      if (!get_first_num(op_params, KM_TAG_MAC_LENGTH, &mac_bits)) {
        return pack_op_result(env, KM_ERROR_MISSING_MAC_LENGTH, 0, 0, {}, {});
      }
      if (mac_bits < min_mac_bits || mac_bits > static_cast<int64_t>(full_bytes * 8) ||
          (mac_bits % 8) != 0) {
        return pack_op_result(env, KM_ERROR_INVALID_MAC_LENGTH, 0, 0, {}, {});
      }
    }
    op->mac_length_bytes = static_cast<uint32_t>(mac_bits / 8);
    op->hmac_alg = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
    op->hmac_ctx = op->hmac_alg ? EVP_MAC_CTX_new(op->hmac_alg) : nullptr;
    if (!op->hmac_ctx) return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    OSSL_PARAM params[2];
    params[0] = OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST,
                                                 const_cast<char *>(dname), 0);
    params[1] = OSSL_PARAM_construct_end();
    if (EVP_MAC_init(op->hmac_ctx, rec.material.data(), rec.material.size(), params) != 1) {
      return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    }
  } else if (rec.algorithm == KM_ALGORITHM_RSA || rec.algorithm == KM_ALGORITHM_EC) {
    op->pkey = pkcs8_to_pkey(rec.material);
    if (!op->pkey) return pack_op_result(env, KM_ERROR_INVALID_KEY_BLOB, 0, 0, {}, {});
    int64_t dig_v = KM_DIGEST_NONE, pad_v = KM_PAD_NONE;
    if (!get_first_num(op_params, KM_TAG_DIGEST, &dig_v)) {
      if (!get_first_num(rec.sw_enforced, KM_TAG_DIGEST, &dig_v)) dig_v = KM_DIGEST_NONE;
    }
    if (has_tag(rec.sw_enforced, KM_TAG_DIGEST) &&
        !has_enum_val(rec.sw_enforced, KM_TAG_DIGEST, static_cast<uint32_t>(dig_v))) {
      return pack_op_result(env, KM_ERROR_INCOMPATIBLE_DIGEST, 0, 0, {}, {});
    }
    op->digest = static_cast<uint32_t>(dig_v);
    if (rec.algorithm == KM_ALGORITHM_RSA) {
      if (!get_first_num(op_params, KM_TAG_PADDING, &pad_v)) {
        if (!get_first_num(rec.sw_enforced, KM_TAG_PADDING, &pad_v)) pad_v = KM_PAD_NONE;
      }
      if (has_tag(rec.sw_enforced, KM_TAG_PADDING) &&
          !has_enum_val(rec.sw_enforced, KM_TAG_PADDING, static_cast<uint32_t>(pad_v))) {
        return pack_op_result(env, KM_ERROR_INCOMPATIBLE_PADDING_MODE, 0, 0, {}, {});
      }
      op->padding = static_cast<uint32_t>(pad_v);
    }
    // Streaming digest sign/verify when digest != NONE
    if ((purpose == KM_PURPOSE_SIGN || purpose == KM_PURPOSE_VERIFY) &&
        op->digest != KM_DIGEST_NONE) {
      const EVP_MD *md = evp_md_for(op->digest);
      if (!md) return pack_op_result(env, KM_ERROR_UNSUPPORTED_DIGEST, 0, 0, {}, {});
      op->md_ctx = EVP_MD_CTX_new();
      if (!op->md_ctx) return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      EVP_PKEY_CTX *pctx = nullptr;
      int ok = (purpose == KM_PURPOSE_SIGN)
                   ? EVP_DigestSignInit(op->md_ctx, &pctx, md, nullptr, op->pkey)
                   : EVP_DigestVerifyInit(op->md_ctx, &pctx, md, nullptr, op->pkey);
      if (ok != 1 || !pctx) return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      if (rec.algorithm == KM_ALGORITHM_RSA) {
        int32_t prc = configure_rsa_pkey_ctx(pctx, op->padding, op->digest, true);
        if (prc != 0) return pack_op_result(env, prc, 0, 0, {}, {});
      }
    }
  } else {
    return pack_op_result(env, KM_ERROR_UNSUPPORTED_ALGORITHM, 0, 0, {}, {});
  }

  prune_ops_locked();
  if (g_ops.size() >= kMaxActiveOps) {
    return pack_op_result(env, KM_ERROR_TOO_MANY_OPERATIONS, 0, 0, {}, {});
  }
  int64_t handle = g_next_handle.fetch_add(1, std::memory_order_relaxed);
  op->handle = handle;
  g_ops[handle] = std::move(op);
  g_op_order.push_back(handle);
  return pack_op_result(env, KS_NO_ERROR, handle, 0, {}, out_params);
}

JNIEXPORT jbyteArray JNICALL Java_SdKeystoreService_nativeUpdate(
    JNIEnv *env, jclass, jlong jhandle, jintArray jtags, jlongArray jnums, jobjectArray jblobs,
    jbyteArray jinput) {
  auto op_params = parse_tag_arrays(env, jtags, jnums, jblobs);
  auto input = jbytes_to_vec(env, jinput);
  std::lock_guard<std::mutex> lock(g_mu);
  auto it = g_ops.find(static_cast<int64_t>(jhandle));
  if (it == g_ops.end()) {
    return pack_op_result(env, KM_ERROR_INVALID_OPERATION_HANDLE, 0, 0, {}, {});
  }
  ActiveOp *op = it->second.get();
  std::vector<uint8_t> output;
  int32_t consumed = static_cast<int32_t>(input.size());

  if (op->algorithm == KM_ALGORITHM_AES) {
    std::vector<uint8_t> aad;
    if (op->block_mode == KM_MODE_GCM && get_first_bytes(op_params, KM_TAG_ASSOCIATED_DATA, &aad) &&
        !aad.empty()) {
      int outl = 0;
      if (EVP_CipherUpdate(op->cipher_ctx, nullptr, &outl, aad.data(),
                           static_cast<int>(aad.size())) != 1) {
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
    }
    if (!input.empty()) {
      if (op->block_mode == KM_MODE_GCM && op->purpose == KM_PURPOSE_DECRYPT) {
        // Hold back trailing mac_length_bytes until finish() so we can verify the GCM tag.
        op->buffered.insert(op->buffered.end(), input.begin(), input.end());
        if (op->buffered.size() > op->mac_length_bytes) {
          size_t avail = op->buffered.size() - op->mac_length_bytes;
          output.resize(avail + 16);
          int outl = 0;
          if (EVP_CipherUpdate(op->cipher_ctx, output.data(), &outl, op->buffered.data(),
                               static_cast<int>(avail)) != 1) {
            return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
          }
          output.resize(static_cast<size_t>(outl));
          op->buffered.erase(op->buffered.begin(), op->buffered.begin() + static_cast<ptrdiff_t>(avail));
        }
      } else {
        output.resize(input.size() + 32);
        int outl = 0;
        if (EVP_CipherUpdate(op->cipher_ctx, output.data(), &outl, input.data(),
                             static_cast<int>(input.size())) != 1) {
          return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
        }
        output.resize(static_cast<size_t>(outl));
      }
    }
  } else if (op->algorithm == KM_ALGORITHM_HMAC) {
    if (!input.empty() && EVP_MAC_update(op->hmac_ctx, input.data(), input.size()) != 1) {
      return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    }
  } else if (op->md_ctx) {
    if (!input.empty()) {
      int ok = (op->purpose == KM_PURPOSE_SIGN)
                   ? EVP_DigestSignUpdate(op->md_ctx, input.data(), input.size())
                   : EVP_DigestVerifyUpdate(op->md_ctx, input.data(), input.size());
      if (ok != 1) return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    }
  } else {
    // Buffered path (RSA encrypt/decrypt, RSA/ECDSA with KM_DIGEST_NONE)
    if (op->buffered.size() + input.size() > 65536) {
      return pack_op_result(env, KM_ERROR_INVALID_INPUT_LENGTH, 0, 0, {}, {});
    }
    op->buffered.insert(op->buffered.end(), input.begin(), input.end());
  }

  return pack_op_result(env, KS_NO_ERROR, op->handle, consumed, output, {});
}

JNIEXPORT jbyteArray JNICALL Java_SdKeystoreService_nativeFinish(
    JNIEnv *env, jclass, jlong jhandle, jintArray jtags, jlongArray jnums, jobjectArray jblobs,
    jbyteArray jinput, jbyteArray jsig) {
  auto op_params = parse_tag_arrays(env, jtags, jnums, jblobs);
  auto input = jbytes_to_vec(env, jinput);
  auto sig = jbytes_to_vec(env, jsig);

  std::unique_ptr<ActiveOp> op;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    auto it = g_ops.find(static_cast<int64_t>(jhandle));
    if (it == g_ops.end()) {
      return pack_op_result(env, KM_ERROR_INVALID_OPERATION_HANDLE, 0, 0, {}, {});
    }
    op = std::move(it->second);
    g_ops.erase(it);
    auto oit = std::find(g_op_order.begin(), g_op_order.end(), static_cast<int64_t>(jhandle));
    if (oit != g_op_order.end()) g_op_order.erase(oit);
  }

  std::vector<uint8_t> output;
  int32_t consumed = static_cast<int32_t>(input.size());

  if (op->algorithm == KM_ALGORITHM_AES) {
    std::vector<uint8_t> aad;
    if (op->block_mode == KM_MODE_GCM && get_first_bytes(op_params, KM_TAG_ASSOCIATED_DATA, &aad) &&
        !aad.empty()) {
      int outl = 0;
      if (EVP_CipherUpdate(op->cipher_ctx, nullptr, &outl, aad.data(),
                           static_cast<int>(aad.size())) != 1) {
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
    }
    if (op->block_mode == KM_MODE_GCM && op->purpose == KM_PURPOSE_DECRYPT) {
      op->buffered.insert(op->buffered.end(), input.begin(), input.end());
      if (op->buffered.size() < op->mac_length_bytes) {
        return pack_op_result(env, KM_ERROR_INVALID_INPUT_LENGTH, 0, 0, {}, {});
      }
      size_t pt_len = op->buffered.size() - op->mac_length_bytes;
      output.resize(pt_len + 32);
      int outl1 = 0, outl2 = 0;
      if (pt_len > 0 &&
          EVP_CipherUpdate(op->cipher_ctx, output.data(), &outl1, op->buffered.data(),
                           static_cast<int>(pt_len)) != 1) {
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
      if (EVP_CIPHER_CTX_ctrl(op->cipher_ctx, EVP_CTRL_GCM_SET_TAG,
                              static_cast<int>(op->mac_length_bytes),
                              op->buffered.data() + pt_len) != 1) {
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
      if (EVP_CipherFinal_ex(op->cipher_ctx, output.data() + outl1, &outl2) != 1) {
        return pack_op_result(env, KM_ERROR_VERIFICATION_FAILED, 0, 0, {}, {});
      }
      output.resize(static_cast<size_t>(outl1 + outl2));
    } else {
      output.resize(input.size() + 64);
      int outl1 = 0, outl2 = 0;
      if (!input.empty() &&
          EVP_CipherUpdate(op->cipher_ctx, output.data(), &outl1, input.data(),
                           static_cast<int>(input.size())) != 1) {
        return pack_op_result(env, KM_ERROR_INVALID_INPUT_LENGTH, 0, 0, {}, {});
      }
      if (EVP_CipherFinal_ex(op->cipher_ctx, output.data() + outl1, &outl2) != 1) {
        return pack_op_result(env, KM_ERROR_INVALID_INPUT_LENGTH, 0, 0, {}, {});
      }
      output.resize(static_cast<size_t>(outl1 + outl2));
      if (op->block_mode == KM_MODE_GCM && op->purpose == KM_PURPOSE_ENCRYPT) {
        std::vector<uint8_t> tag(op->mac_length_bytes);
        if (EVP_CIPHER_CTX_ctrl(op->cipher_ctx, EVP_CTRL_GCM_GET_TAG,
                                static_cast<int>(op->mac_length_bytes), tag.data()) != 1) {
          return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
        }
        output.insert(output.end(), tag.begin(), tag.end());
      }
    }
  } else if (op->algorithm == KM_ALGORITHM_HMAC) {
    if (!input.empty() && EVP_MAC_update(op->hmac_ctx, input.data(), input.size()) != 1) {
      return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    }
    uint8_t full[64];
    size_t outl = sizeof(full);
    if (EVP_MAC_final(op->hmac_ctx, full, &outl, sizeof(full)) != 1) {
      return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    }
    if (op->purpose == KM_PURPOSE_SIGN) {
      size_t want = std::min<size_t>(outl, op->mac_length_bytes);
      output.assign(full, full + want);
    } else {
      if (sig.empty() || sig.size() > outl || CRYPTO_memcmp(full, sig.data(), sig.size()) != 0) {
        sd_keyblob::wipe_bytes(full, sizeof(full));
        return pack_op_result(env, KM_ERROR_VERIFICATION_FAILED, 0, 0, {}, {});
      }
    }
    sd_keyblob::wipe_bytes(full, sizeof(full));
  } else if (op->md_ctx) {
    if (!input.empty()) {
      int ok = (op->purpose == KM_PURPOSE_SIGN)
                   ? EVP_DigestSignUpdate(op->md_ctx, input.data(), input.size())
                   : EVP_DigestVerifyUpdate(op->md_ctx, input.data(), input.size());
      if (ok != 1) return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    }
    if (op->purpose == KM_PURPOSE_SIGN) {
      size_t slen = 0;
      if (EVP_DigestSignFinal(op->md_ctx, nullptr, &slen) != 1 || slen == 0) {
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
      output.resize(slen);
      if (EVP_DigestSignFinal(op->md_ctx, output.data(), &slen) != 1) {
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
      output.resize(slen);
    } else {
      if (EVP_DigestVerifyFinal(op->md_ctx, sig.data(), sig.size()) != 1) {
        return pack_op_result(env, KM_ERROR_VERIFICATION_FAILED, 0, 0, {}, {});
      }
    }
  } else if (op->algorithm == KM_ALGORITHM_RSA || op->algorithm == KM_ALGORITHM_EC) {
    op->buffered.insert(op->buffered.end(), input.begin(), input.end());
    EVP_PKEY_CTX *pctx = EVP_PKEY_CTX_new(op->pkey, nullptr);
    if (!pctx) return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
    auto free_pctx = [&]() { EVP_PKEY_CTX_free(pctx); };

    if (op->purpose == KM_PURPOSE_ENCRYPT || op->purpose == KM_PURPOSE_DECRYPT) {
      if (op->algorithm != KM_ALGORITHM_RSA) {
        free_pctx();
        return pack_op_result(env, KM_ERROR_UNSUPPORTED_PURPOSE, 0, 0, {}, {});
      }
      int init_ok = (op->purpose == KM_PURPOSE_ENCRYPT) ? EVP_PKEY_encrypt_init(pctx)
                                                        : EVP_PKEY_decrypt_init(pctx);
      if (init_ok != 1) {
        free_pctx();
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
      int32_t prc = configure_rsa_pkey_ctx(pctx, op->padding, op->digest, false);
      if (prc != 0) {
        free_pctx();
        return pack_op_result(env, prc, 0, 0, {}, {});
      }
      size_t outl = 0;
      int sz_ok = (op->purpose == KM_PURPOSE_ENCRYPT)
                      ? EVP_PKEY_encrypt(pctx, nullptr, &outl, op->buffered.data(), op->buffered.size())
                      : EVP_PKEY_decrypt(pctx, nullptr, &outl, op->buffered.data(), op->buffered.size());
      if (sz_ok != 1 || outl == 0) {
        free_pctx();
        return pack_op_result(env, KM_ERROR_INVALID_INPUT_LENGTH, 0, 0, {}, {});
      }
      output.resize(outl);
      int run_ok = (op->purpose == KM_PURPOSE_ENCRYPT)
                       ? EVP_PKEY_encrypt(pctx, output.data(), &outl, op->buffered.data(), op->buffered.size())
                       : EVP_PKEY_decrypt(pctx, output.data(), &outl, op->buffered.data(), op->buffered.size());
      free_pctx();
      if (run_ok != 1) {
        return pack_op_result(env, KM_ERROR_INVALID_INPUT_LENGTH, 0, 0, {}, {});
      }
      output.resize(outl);
    } else if (op->purpose == KM_PURPOSE_SIGN) {
      if (EVP_PKEY_sign_init(pctx) != 1) {
        free_pctx();
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
      if (op->algorithm == KM_ALGORITHM_RSA) {
        int32_t prc = configure_rsa_pkey_ctx(pctx, op->padding, op->digest, true);
        if (prc != 0) {
          free_pctx();
          return pack_op_result(env, prc, 0, 0, {}, {});
        }
      }
      size_t slen = 0;
      if (EVP_PKEY_sign(pctx, nullptr, &slen, op->buffered.data(), op->buffered.size()) != 1 ||
          slen == 0) {
        free_pctx();
        return pack_op_result(env, KM_ERROR_INVALID_INPUT_LENGTH, 0, 0, {}, {});
      }
      output.resize(slen);
      if (EVP_PKEY_sign(pctx, output.data(), &slen, op->buffered.data(), op->buffered.size()) != 1) {
        free_pctx();
        return pack_op_result(env, KM_ERROR_INVALID_INPUT_LENGTH, 0, 0, {}, {});
      }
      output.resize(slen);
      free_pctx();
    } else if (op->purpose == KM_PURPOSE_VERIFY) {
      if (EVP_PKEY_verify_init(pctx) != 1) {
        free_pctx();
        return pack_op_result(env, KS_SYSTEM_ERROR, 0, 0, {}, {});
      }
      if (op->algorithm == KM_ALGORITHM_RSA) {
        int32_t prc = configure_rsa_pkey_ctx(pctx, op->padding, op->digest, true);
        if (prc != 0) {
          free_pctx();
          return pack_op_result(env, prc, 0, 0, {}, {});
        }
      }
      int vrc = EVP_PKEY_verify(pctx, sig.data(), sig.size(),
                                op->buffered.data(), op->buffered.size());
      free_pctx();
      if (vrc != 1) {
        return pack_op_result(env, KM_ERROR_VERIFICATION_FAILED, 0, 0, {}, {});
      }
    } else {
      free_pctx();
      return pack_op_result(env, KM_ERROR_UNSUPPORTED_PURPOSE, 0, 0, {}, {});
    }
  } else {
    return pack_op_result(env, KM_ERROR_UNIMPLEMENTED, 0, 0, {}, {});
  }

  return pack_op_result(env, KS_NO_ERROR, 0, consumed, output, {});
}

JNIEXPORT jint JNICALL Java_SdKeystoreService_nativeAbort(JNIEnv *, jclass, jlong jhandle) {
  std::lock_guard<std::mutex> lock(g_mu);
  auto it = g_ops.find(static_cast<int64_t>(jhandle));
  if (it == g_ops.end()) return KM_ERROR_INVALID_OPERATION_HANDLE;
  g_ops.erase(it);
  auto oit = std::find(g_op_order.begin(), g_op_order.end(), static_cast<int64_t>(jhandle));
  if (oit != g_op_order.end()) g_op_order.erase(oit);
  return KS_NO_ERROR;
}

// ---------------------------------------------------------------------------
// Software Key Attestation v3 (OID 1.3.6.1.4.1.11129.2.1.17)
// ---------------------------------------------------------------------------
static void der_append_len(std::vector<uint8_t> &out, size_t len) {
  if (len < 128) {
    out.push_back(static_cast<uint8_t>(len));
  } else if (len < 256) {
    out.push_back(0x81);
    out.push_back(static_cast<uint8_t>(len));
  } else if (len < 65536) {
    out.push_back(0x82);
    out.push_back(static_cast<uint8_t>((len >> 8) & 0xff));
    out.push_back(static_cast<uint8_t>(len & 0xff));
  } else {
    out.push_back(0x83);
    out.push_back(static_cast<uint8_t>((len >> 16) & 0xff));
    out.push_back(static_cast<uint8_t>((len >> 8) & 0xff));
    out.push_back(static_cast<uint8_t>(len & 0xff));
  }
}

static std::vector<uint8_t> der_tlv(uint8_t tag, const std::vector<uint8_t> &body) {
  std::vector<uint8_t> out;
  out.reserve(body.size() + 6);
  out.push_back(tag);
  der_append_len(out, body.size());
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

static std::vector<uint8_t> der_ctx_explicit(uint32_t tag_num, const std::vector<uint8_t> &inner) {
  std::vector<uint8_t> out;
  if (tag_num < 31) {
    out.push_back(static_cast<uint8_t>(0xA0U | tag_num));
  } else {
    out.push_back(0xBFU);
    uint8_t tmp[6];
    int n = 0;
    uint32_t v = tag_num;
    do {
      tmp[n++] = static_cast<uint8_t>(v & 0x7FU);
      v >>= 7;
    } while (v > 0 && n < 6);
    for (int i = n - 1; i >= 0; --i) {
      out.push_back(static_cast<uint8_t>(tmp[i] | (i > 0 ? 0x80U : 0U)));
    }
  }
  der_append_len(out, inner.size());
  out.insert(out.end(), inner.begin(), inner.end());
  return out;
}

static std::vector<uint8_t> der_int64(uint8_t tag, int64_t val) {
  uint8_t buf[9];
  int len = 0;
  uint64_t u = static_cast<uint64_t>(val);
  if (val >= 0) {
    bool started = false;
    for (int shift = 56; shift >= 0; shift -= 8) {
      uint8_t b = static_cast<uint8_t>((u >> shift) & 0xff);
      if (!started && b == 0 && shift > 0) continue;
      if (!started && (b & 0x80U) != 0) buf[len++] = 0x00;
      buf[len++] = b;
      started = true;
    }
  } else {
    for (int shift = 56; shift >= 0; shift -= 8) {
      buf[len++] = static_cast<uint8_t>((u >> shift) & 0xff);
    }
  }
  return der_tlv(tag, std::vector<uint8_t>(buf, buf + len));
}

static int64_t km_ec_curve_for_bits(int64_t bits) {
  switch (bits) {
    case 224: return 0; // KM_EC_CURVE_P_224
    case 256: return 1; // KM_EC_CURVE_P_256
    case 384: return 2; // KM_EC_CURVE_P_384
    case 521: return 3; // KM_EC_CURVE_P_521
    default: return -1;
  }
}

static bool has_device_id_attestation_tag(const std::vector<TagParam> &params) {
  for (const auto &p : params) {
    if ((p.tag >= KM_TAG_ATTESTATION_ID_BRAND && p.tag <= KM_TAG_ATTESTATION_ID_MODEL) ||
        p.tag == KM_TAG_ATTESTATION_ID_SECOND_IMEI) {
      return true;
    }
  }
  return false;
}

static std::vector<uint8_t> build_key_description_der(
    const KeyRecord &rec, const std::vector<uint8_t> &challenge,
    const std::vector<uint8_t> &app_id) {
  // AuthorizationList (softwareEnforced) in strictly ascending tag order:
  // [1] purpose SET OF INTEGER, [2] algorithm INTEGER, [3] keySize INTEGER,
  // [4] blockMode SET OF INTEGER, [5] digest SET OF INTEGER, [6] padding SET OF INTEGER,
  // [7] callerNonce NULL, [8] minMacLength INTEGER, [10] ecCurve INTEGER,
  // [200] rsaPublicExponent, [400] activeDateTime, [401] originationExpireDateTime,
  // [402] usageExpireDateTime, [503] noAuthRequired NULL, [701] creationDateTime,
  // [702] origin, [705] osVersion (90000), [706] osPatchLevel (201909),
  // [709] attestationApplicationId.
  std::vector<uint8_t> sw_body;
  auto append_field = [&](uint32_t tnum, const std::vector<uint8_t> &inner) {
    auto wrapped = der_ctx_explicit(tnum, inner);
    sw_body.insert(sw_body.end(), wrapped.begin(), wrapped.end());
  };
  auto collect_set_ints = [&](uint32_t full_tag) -> std::vector<uint8_t> {
    std::vector<int64_t> vals;
    for (const auto &p : rec.sw_enforced) {
      if (p.tag == full_tag) vals.push_back(p.num);
    }
    std::sort(vals.begin(), vals.end());
    vals.erase(std::unique(vals.begin(), vals.end()), vals.end());
    if (vals.empty()) return {};
    std::vector<uint8_t> set_body;
    for (int64_t v : vals) {
      auto iv = der_int64(0x02, v);
      set_body.insert(set_body.end(), iv.begin(), iv.end());
    }
    return der_tlv(0x31, set_body);
  };

  if (auto s = collect_set_ints(KM_TAG_PURPOSE); !s.empty()) append_field(1, s);
  append_field(2, der_int64(0x02, static_cast<int64_t>(rec.algorithm)));
  int64_t ksize = 0;
  if (get_first_num(rec.sw_enforced, KM_TAG_KEY_SIZE, &ksize) && ksize > 0) {
    append_field(3, der_int64(0x02, ksize));
  }
  if (auto s = collect_set_ints(KM_TAG_BLOCK_MODE); !s.empty()) append_field(4, s);
  if (auto s = collect_set_ints(KM_TAG_DIGEST); !s.empty()) append_field(5, s);
  if (auto s = collect_set_ints(KM_TAG_PADDING); !s.empty()) append_field(6, s);
  if (has_tag(rec.sw_enforced, KM_TAG_CALLER_NONCE)) {
    append_field(7, der_tlv(0x05, {}));
  }
  int64_t min_mac = 0;
  if (get_first_num(rec.sw_enforced, KM_TAG_MIN_MAC_LENGTH, &min_mac) && min_mac > 0) {
    append_field(8, der_int64(0x02, min_mac));
  }
  if (rec.algorithm == KM_ALGORITHM_EC) {
    int64_t curve = -1;
    if (!get_first_num(rec.sw_enforced, KM_TAG_EC_CURVE, &curve) || curve < 0) {
      curve = km_ec_curve_for_bits(ksize > 0 ? ksize : 256);
    }
    if (curve >= 0) {
      append_field(10, der_int64(0x02, curve));
    }
  }
  int64_t rsa_exp = 0;
  if (get_first_num(rec.sw_enforced, KM_TAG_RSA_PUBLIC_EXPONENT, &rsa_exp) && rsa_exp > 0) {
    append_field(200, der_int64(0x02, rsa_exp));
  }
  int64_t active_dt = 0;
  if (get_first_num(rec.sw_enforced, KM_TAG_ACTIVE_DATETIME, &active_dt) && active_dt > 0) {
    append_field(400, der_int64(0x02, active_dt));
  }
  int64_t orig_exp_dt = 0;
  if (get_first_num(rec.sw_enforced, KM_TAG_ORIGINATION_EXPIRE_DATETIME, &orig_exp_dt) &&
      orig_exp_dt > 0) {
    append_field(401, der_int64(0x02, orig_exp_dt));
  }
  int64_t usage_exp_dt = 0;
  if (get_first_num(rec.sw_enforced, KM_TAG_USAGE_EXPIRE_DATETIME, &usage_exp_dt) &&
      usage_exp_dt > 0) {
    append_field(402, der_int64(0x02, usage_exp_dt));
  }
  if (has_tag(rec.sw_enforced, KM_TAG_NO_AUTH_REQUIRED)) {
    append_field(503, der_tlv(0x05, {})); // NULL
  }
  int64_t ctime = now_epoch_ms();
  (void)get_first_num(rec.sw_enforced, KM_TAG_CREATION_DATETIME, &ctime);
  append_field(701, der_int64(0x02, ctime));
  int64_t origin = KM_ORIGIN_GENERATED;
  (void)get_first_num(rec.sw_enforced, KM_TAG_ORIGIN, &origin);
  append_field(702, der_int64(0x02, origin));
  append_field(705, der_int64(0x02, 90000));
  append_field(706, der_int64(0x02, 201909));
  if (!app_id.empty()) {
    append_field(709, der_tlv(0x04, app_id));
  }

  std::vector<uint8_t> kd;
  auto push = [&](const std::vector<uint8_t> &elem) {
    kd.insert(kd.end(), elem.begin(), elem.end());
  };
  push(der_int64(0x02, 3));          // attestationVersion = 3 (Android 9)
  push(der_int64(0x0A, 0));          // attestationSecurityLevel = Software (0)
  push(der_int64(0x02, 4));          // keymasterVersion = 4
  push(der_int64(0x0A, 0));          // keymasterSecurityLevel = Software (0)
  push(der_tlv(0x04, challenge));    // attestationChallenge OCTET STRING
  push(der_tlv(0x04, {}));           // uniqueId OCTET STRING (empty)
  push(der_tlv(0x30, sw_body));      // softwareEnforced AuthorizationList
  push(der_tlv(0x30, {}));           // teeEnforced AuthorizationList (empty for software)
  return der_tlv(0x30, kd);
}

static bool x509_to_der(X509 *cert, std::vector<uint8_t> &out) {
  int len = i2d_X509(cert, nullptr);
  if (len <= 0) return false;
  out.resize(static_cast<size_t>(len));
  unsigned char *p = out.data();
  return i2d_X509(cert, &p) == len;
}

// Official AOSP software attestation keys and certificate chains
// (from AOSP system/keymaster/contexts/soft_attestation_cert.cpp, Apache-2.0).
static const uint8_t kAospRsaAttestKey[] = {
    0x30, 0x82, 0x02, 0x5d, 0x02, 0x01, 0x00, 0x02, 0x81, 0x81, 0x00, 0xc0, 0x83, 0x23, 0xdc, 0x56,
    0x88, 0x1b, 0xb8, 0x30, 0x20, 0x69, 0xf5, 0xb0, 0x85, 0x61, 0xc6, 0xee, 0xbe, 0x7f, 0x05, 0xe2,
    0xf5, 0xa8, 0x42, 0x04, 0x8a, 0xbe, 0x8b, 0x47, 0xbe, 0x76, 0xfe, 0xae, 0xf2, 0x5c, 0xf2, 0x9b,
    0x2a, 0xfa, 0x32, 0x00, 0x14, 0x16, 0x01, 0x42, 0x99, 0x89, 0xa1, 0x5f, 0xcf, 0xc6, 0x81, 0x5e,
    0xb3, 0x63, 0x58, 0x3c, 0x2f, 0xd2, 0xf2, 0x0b, 0xe4, 0x98, 0x32, 0x83, 0xdd, 0x81, 0x4b, 0x16,
    0xd7, 0xe1, 0x85, 0x41, 0x7a, 0xe5, 0x4a, 0xbc, 0x29, 0x6a, 0x3a, 0x6d, 0xb5, 0xc0, 0x04, 0x08,
    0x3b, 0x68, 0xc5, 0x56, 0xc1, 0xf0, 0x23, 0x39, 0x91, 0x64, 0x19, 0x86, 0x4d, 0x50, 0xb7, 0x4d,
    0x40, 0xae, 0xca, 0x48, 0x4c, 0x77, 0x35, 0x6c, 0x89, 0x5a, 0x0c, 0x27, 0x5a, 0xbf, 0xac, 0x49,
    0x9d, 0x5d, 0x7d, 0x23, 0x62, 0xf2, 0x9c, 0x5e, 0x02, 0xe8, 0x71, 0x02, 0x03, 0x01, 0x00, 0x01,
    0x02, 0x81, 0x81, 0x00, 0xbe, 0x86, 0x0b, 0x0b, 0x99, 0xa8, 0x02, 0xa6, 0xfb, 0x1a, 0x59, 0x43,
    0x8a, 0x7b, 0xb7, 0x15, 0x06, 0x5b, 0x09, 0xa3, 0x6d, 0xc6, 0xe9, 0xca, 0xcc, 0x6b, 0xf3, 0xc0,
    0x2c, 0x34, 0xd7, 0xd7, 0x9e, 0x94, 0xc6, 0x60, 0x64, 0x28, 0xd8, 0x8c, 0x7b, 0x7f, 0x65, 0x77,
    0xc1, 0xcd, 0xea, 0x64, 0x07, 0x4a, 0xbe, 0x8e, 0x72, 0x86, 0xdf, 0x1f, 0x08, 0x11, 0xdc, 0x97,
    0x28, 0x26, 0x08, 0x68, 0xde, 0x95, 0xd3, 0x2e, 0xfc, 0x96, 0xb6, 0xd0, 0x84, 0xff, 0x27, 0x1a,
    0x5f, 0x60, 0xde, 0xfc, 0xc7, 0x03, 0xe7, 0xa3, 0x8e, 0x6e, 0x29, 0xba, 0x9a, 0x3c, 0x5f, 0xc2,
    0xc2, 0x80, 0x76, 0xb6, 0xa8, 0x96, 0xaf, 0x1d, 0x34, 0xd7, 0x88, 0x28, 0xce, 0x9b, 0xdd, 0xb1,
    0xf3, 0x4f, 0x9c, 0x94, 0x04, 0x43, 0x07, 0x81, 0x29, 0x8e, 0x20, 0x13, 0x16, 0x72, 0x5b, 0xbd,
    0xbc, 0x99, 0x3a, 0x41, 0x02, 0x41, 0x00, 0xe1, 0xc6, 0xd9, 0x27, 0x64, 0x6c, 0x09, 0x16, 0xec,
    0x36, 0x82, 0x6d, 0x59, 0x49, 0x83, 0x74, 0x0c, 0x21, 0xf1, 0xb0, 0x74, 0xc4, 0xa1, 0xa5, 0x98,
    0x67, 0xc6, 0x69, 0x79, 0x5c, 0x85, 0xd3, 0xdc, 0x46, 0x4c, 0x5b, 0x92, 0x9e, 0x94, 0xbf, 0xb3,
    0x4e, 0x0d, 0xcc, 0x50, 0x14, 0xb1, 0x0f, 0x13, 0x34, 0x1a, 0xb7, 0xfd, 0xd5, 0xf6, 0x04, 0x14,
    0xd2, 0xa3, 0x26, 0xca, 0xd4, 0x1c, 0xc5, 0x02, 0x41, 0x00, 0xda, 0x48, 0x59, 0x97, 0x78, 0x5c,
    0xd5, 0x63, 0x0f, 0xb0, 0xfd, 0x8c, 0x52, 0x54, 0xf9, 0x8e, 0x53, 0x8e, 0x18, 0x98, 0x3a, 0xae,
    0x9e, 0x6b, 0x7e, 0x6a, 0x5a, 0x7b, 0x5d, 0x34, 0x37, 0x55, 0xb9, 0x21, 0x8e, 0xbd, 0x40, 0x32,
    0x0d, 0x28, 0x38, 0x7d, 0x78, 0x9f, 0x76, 0xfa, 0x21, 0x8b, 0xcc, 0x2d, 0x8b, 0x68, 0xa5, 0xf6,
    0x41, 0x8f, 0xbb, 0xec, 0xa5, 0x17, 0x9a, 0xb3, 0xaf, 0xbd, 0x02, 0x40, 0x50, 0xfe, 0xfc, 0x32,
    0x64, 0x95, 0x59, 0x61, 0x6e, 0xd6, 0x53, 0x4e, 0x15, 0x45, 0x09, 0x32, 0x9d, 0x93, 0xa3, 0xd8,
    0x10, 0xdb, 0xe5, 0xbd, 0xb9, 0x82, 0x29, 0x2c, 0xf7, 0x8b, 0xd8, 0xba, 0xdb, 0x80, 0x20, 0xae,
    0x8d, 0x57, 0xf4, 0xb7, 0x1d, 0x05, 0x38, 0x6f, 0xfe, 0x9e, 0x9d, 0xb2, 0x71, 0xca, 0x34, 0x77,
    0xa3, 0x49, 0x99, 0xdb, 0x76, 0xf8, 0xe5, 0xec, 0xe9, 0xc0, 0xd4, 0x9d, 0x02, 0x40, 0x15, 0xb7,
    0x4c, 0xf2, 0x7c, 0xce, 0xff, 0x8b, 0xb3, 0x6b, 0xf0, 0x4d, 0x9d, 0x83, 0x46, 0xb0, 0x9a, 0x2f,
    0x70, 0xd2, 0xf4, 0x43, 0x9b, 0x0f, 0x26, 0xac, 0x7e, 0x03, 0xf7, 0xe9, 0xd1, 0xf7, 0x7d, 0x4b,
    0x91, 0x5f, 0xd2, 0x9b, 0x28, 0x23, 0xf0, 0x3a, 0xcb, 0x5d, 0x52, 0x00, 0xe0, 0x85, 0x7f, 0xf2,
    0xa8, 0x03, 0xe9, 0x3e, 0xee, 0x96, 0xd6, 0x23, 0x5c, 0xe9, 0x54, 0x42, 0xbc, 0x21, 0x02, 0x41,
    0x00, 0x90, 0xa7, 0x45, 0xda, 0x89, 0x70, 0xb2, 0xcd, 0x64, 0x96, 0x60, 0x32, 0x42, 0x28, 0xc5,
    0xf8, 0x28, 0x56, 0xff, 0xd6, 0x65, 0xba, 0x9a, 0x85, 0xc8, 0xd6, 0x0f, 0x1b, 0x8b, 0xee, 0x71,
    0x7e, 0xcd, 0x2c, 0x72, 0xea, 0xe0, 0x1d, 0xad, 0x86, 0xba, 0x76, 0x54, 0xd4, 0xcf, 0x45, 0xad,
    0xb5, 0xf1, 0xf2, 0xb3, 0x1d, 0x9f, 0x81, 0x22, 0xcf, 0xa5, 0xf1, 0xa5, 0x57, 0x0f, 0x9b, 0x2d,
    0x25,
};

static const uint8_t kAospRsaAttestCert[] = {
    0x30, 0x82, 0x02, 0xb6, 0x30, 0x82, 0x02, 0x1f, 0xa0, 0x03, 0x02, 0x01, 0x02, 0x02, 0x02, 0x10,
    0x00, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00,
    0x30, 0x63, 0x31, 0x0b, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13, 0x02, 0x55, 0x53, 0x31,
    0x13, 0x30, 0x11, 0x06, 0x03, 0x55, 0x04, 0x08, 0x0c, 0x0a, 0x43, 0x61, 0x6c, 0x69, 0x66, 0x6f,
    0x72, 0x6e, 0x69, 0x61, 0x31, 0x16, 0x30, 0x14, 0x06, 0x03, 0x55, 0x04, 0x07, 0x0c, 0x0d, 0x4d,
    0x6f, 0x75, 0x6e, 0x74, 0x61, 0x69, 0x6e, 0x20, 0x56, 0x69, 0x65, 0x77, 0x31, 0x15, 0x30, 0x13,
    0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c, 0x0c, 0x47, 0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x2c, 0x20, 0x49,
    0x6e, 0x63, 0x2e, 0x31, 0x10, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x04, 0x0b, 0x0c, 0x07, 0x41, 0x6e,
    0x64, 0x72, 0x6f, 0x69, 0x64, 0x30, 0x1e, 0x17, 0x0d, 0x31, 0x36, 0x30, 0x31, 0x30, 0x34, 0x31,
    0x32, 0x34, 0x30, 0x35, 0x33, 0x5a, 0x17, 0x0d, 0x33, 0x35, 0x31, 0x32, 0x33, 0x30, 0x31, 0x32,
    0x34, 0x30, 0x35, 0x33, 0x5a, 0x30, 0x76, 0x31, 0x0b, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06,
    0x13, 0x02, 0x55, 0x53, 0x31, 0x13, 0x30, 0x11, 0x06, 0x03, 0x55, 0x04, 0x08, 0x0c, 0x0a, 0x43,
    0x61, 0x6c, 0x69, 0x66, 0x6f, 0x72, 0x6e, 0x69, 0x61, 0x31, 0x15, 0x30, 0x13, 0x06, 0x03, 0x55,
    0x04, 0x0a, 0x0c, 0x0c, 0x47, 0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x2c, 0x20, 0x49, 0x6e, 0x63, 0x2e,
    0x31, 0x10, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x04, 0x0b, 0x0c, 0x07, 0x41, 0x6e, 0x64, 0x72, 0x6f,
    0x69, 0x64, 0x31, 0x29, 0x30, 0x27, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x20, 0x41, 0x6e, 0x64,
    0x72, 0x6f, 0x69, 0x64, 0x20, 0x53, 0x6f, 0x66, 0x74, 0x77, 0x61, 0x72, 0x65, 0x20, 0x41, 0x74,
    0x74, 0x65, 0x73, 0x74, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x4b, 0x65, 0x79, 0x30, 0x81, 0x9f,
    0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00, 0x03,
    0x81, 0x8d, 0x00, 0x30, 0x81, 0x89, 0x02, 0x81, 0x81, 0x00, 0xc0, 0x83, 0x23, 0xdc, 0x56, 0x88,
    0x1b, 0xb8, 0x30, 0x20, 0x69, 0xf5, 0xb0, 0x85, 0x61, 0xc6, 0xee, 0xbe, 0x7f, 0x05, 0xe2, 0xf5,
    0xa8, 0x42, 0x04, 0x8a, 0xbe, 0x8b, 0x47, 0xbe, 0x76, 0xfe, 0xae, 0xf2, 0x5c, 0xf2, 0x9b, 0x2a,
    0xfa, 0x32, 0x00, 0x14, 0x16, 0x01, 0x42, 0x99, 0x89, 0xa1, 0x5f, 0xcf, 0xc6, 0x81, 0x5e, 0xb3,
    0x63, 0x58, 0x3c, 0x2f, 0xd2, 0xf2, 0x0b, 0xe4, 0x98, 0x32, 0x83, 0xdd, 0x81, 0x4b, 0x16, 0xd7,
    0xe1, 0x85, 0x41, 0x7a, 0xe5, 0x4a, 0xbc, 0x29, 0x6a, 0x3a, 0x6d, 0xb5, 0xc0, 0x04, 0x08, 0x3b,
    0x68, 0xc5, 0x56, 0xc1, 0xf0, 0x23, 0x39, 0x91, 0x64, 0x19, 0x86, 0x4d, 0x50, 0xb7, 0x4d, 0x40,
    0xae, 0xca, 0x48, 0x4c, 0x77, 0x35, 0x6c, 0x89, 0x5a, 0x0c, 0x27, 0x5a, 0xbf, 0xac, 0x49, 0x9d,
    0x5d, 0x7d, 0x23, 0x62, 0xf2, 0x9c, 0x5e, 0x02, 0xe8, 0x71, 0x02, 0x03, 0x01, 0x00, 0x01, 0xa3,
    0x66, 0x30, 0x64, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d, 0x0e, 0x04, 0x16, 0x04, 0x14, 0xd4, 0x0c,
    0x10, 0x1b, 0xf8, 0xcd, 0x63, 0xb9, 0xf7, 0x39, 0x52, 0xb5, 0x0e, 0x13, 0x5c, 0xa6, 0xd7, 0x99,
    0x93, 0x86, 0x30, 0x1f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04, 0x18, 0x30, 0x16, 0x80, 0x14, 0x29,
    0xfa, 0xf1, 0xac, 0xcc, 0x4d, 0xd2, 0x4c, 0x96, 0x40, 0x27, 0x75, 0xb6, 0xb0, 0xe9, 0x32, 0xe5,
    0x07, 0xfe, 0x2e, 0x30, 0x12, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04, 0x08, 0x30,
    0x06, 0x01, 0x01, 0xff, 0x02, 0x01, 0x00, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x1d, 0x0f, 0x01, 0x01,
    0xff, 0x04, 0x04, 0x03, 0x02, 0x02, 0x84, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7,
    0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00, 0x03, 0x81, 0x81, 0x00, 0x9e, 0x2d, 0x48, 0x5f, 0x8c, 0x67,
    0x33, 0xdc, 0x1a, 0x85, 0xad, 0x99, 0xd7, 0x50, 0x23, 0xea, 0x14, 0xec, 0x43, 0xb0, 0xe1, 0x9d,
    0xea, 0xc2, 0x23, 0x46, 0x1e, 0x72, 0xb5, 0x19, 0xdc, 0x60, 0x22, 0xe4, 0xa5, 0x68, 0x31, 0x6c,
    0x0b, 0x55, 0xc4, 0xe6, 0x9c, 0xa2, 0x2d, 0x9f, 0x3a, 0x4f, 0x93, 0x6b, 0x31, 0x8b, 0x16, 0x78,
    0x16, 0x0d, 0x88, 0xcb, 0xd9, 0x8b, 0xcc, 0x80, 0x9d, 0x84, 0xf0, 0xc2, 0x27, 0xe3, 0x6b, 0x38,
    0xf1, 0xfd, 0xd1, 0xe7, 0x17, 0x72, 0x31, 0x59, 0x35, 0x7d, 0x96, 0xf3, 0xc5, 0x7f, 0xab, 0x9d,
    0x8f, 0x96, 0x61, 0x26, 0x4f, 0xb2, 0xbe, 0x81, 0xbb, 0x0d, 0x49, 0x04, 0x22, 0x8a, 0xce, 0x9f,
    0xf7, 0xf5, 0x42, 0x2e, 0x25, 0x44, 0xfa, 0x21, 0x07, 0x12, 0x5a, 0x83, 0xb5, 0x55, 0xad, 0x18,
    0x82, 0xf8, 0x40, 0x14, 0x9b, 0x9c, 0x20, 0x63, 0x04, 0x7f,
};

static const uint8_t kAospRsaAttestRootCert[] = {
    0x30, 0x82, 0x02, 0xa7, 0x30, 0x82, 0x02, 0x10, 0xa0, 0x03, 0x02, 0x01, 0x02, 0x02, 0x09, 0x00,
    0xff, 0x94, 0xd9, 0xdd, 0x9f, 0x07, 0xc8, 0x0c, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86,
    0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00, 0x30, 0x63, 0x31, 0x0b, 0x30, 0x09, 0x06, 0x03, 0x55,
    0x04, 0x06, 0x13, 0x02, 0x55, 0x53, 0x31, 0x13, 0x30, 0x11, 0x06, 0x03, 0x55, 0x04, 0x08, 0x0c,
    0x0a, 0x43, 0x61, 0x6c, 0x69, 0x66, 0x6f, 0x72, 0x6e, 0x69, 0x61, 0x31, 0x16, 0x30, 0x14, 0x06,
    0x03, 0x55, 0x04, 0x07, 0x0c, 0x0d, 0x4d, 0x6f, 0x75, 0x6e, 0x74, 0x61, 0x69, 0x6e, 0x20, 0x56,
    0x69, 0x65, 0x77, 0x31, 0x15, 0x30, 0x13, 0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c, 0x0c, 0x47, 0x6f,
    0x6f, 0x67, 0x6c, 0x65, 0x2c, 0x20, 0x49, 0x6e, 0x63, 0x2e, 0x31, 0x10, 0x30, 0x0e, 0x06, 0x03,
    0x55, 0x04, 0x0b, 0x0c, 0x07, 0x41, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x30, 0x1e, 0x17, 0x0d,
    0x31, 0x36, 0x30, 0x31, 0x30, 0x34, 0x31, 0x32, 0x33, 0x31, 0x30, 0x38, 0x5a, 0x17, 0x0d, 0x33,
    0x35, 0x31, 0x32, 0x33, 0x30, 0x31, 0x32, 0x33, 0x31, 0x30, 0x38, 0x5a, 0x30, 0x63, 0x31, 0x0b,
    0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13, 0x02, 0x55, 0x53, 0x31, 0x13, 0x30, 0x11, 0x06,
    0x03, 0x55, 0x04, 0x08, 0x0c, 0x0a, 0x43, 0x61, 0x6c, 0x69, 0x66, 0x6f, 0x72, 0x6e, 0x69, 0x61,
    0x31, 0x16, 0x30, 0x14, 0x06, 0x03, 0x55, 0x04, 0x07, 0x0c, 0x0d, 0x4d, 0x6f, 0x75, 0x6e, 0x74,
    0x61, 0x69, 0x6e, 0x20, 0x56, 0x69, 0x65, 0x77, 0x31, 0x15, 0x30, 0x13, 0x06, 0x03, 0x55, 0x04,
    0x0a, 0x0c, 0x0c, 0x47, 0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x2c, 0x20, 0x49, 0x6e, 0x63, 0x2e, 0x31,
    0x10, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x04, 0x0b, 0x0c, 0x07, 0x41, 0x6e, 0x64, 0x72, 0x6f, 0x69,
    0x64, 0x30, 0x81, 0x9f, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01,
    0x01, 0x05, 0x00, 0x03, 0x81, 0x8d, 0x00, 0x30, 0x81, 0x89, 0x02, 0x81, 0x81, 0x00, 0xa2, 0x6b,
    0xad, 0xeb, 0x6e, 0x2e, 0x44, 0x61, 0xef, 0xd5, 0x0e, 0x82, 0xe6, 0xb7, 0x94, 0xd1, 0x75, 0x23,
    0x1f, 0x77, 0x9b, 0x63, 0x91, 0x63, 0xff, 0xf7, 0xaa, 0xff, 0x0b, 0x72, 0x47, 0x4e, 0xc0, 0x2c,
    0x43, 0xec, 0x33, 0x7c, 0xd7, 0xac, 0xed, 0x40, 0x3e, 0x8c, 0x28, 0xa0, 0x66, 0xd5, 0xf7, 0x87,
    0x0b, 0x33, 0x97, 0xde, 0x0e, 0xb8, 0x4e, 0x13, 0x40, 0xab, 0xaf, 0xa5, 0x27, 0xbf, 0x95, 0x69,
    0xa0, 0x31, 0xdb, 0x06, 0x52, 0x65, 0xf8, 0x44, 0x59, 0x57, 0x61, 0xf0, 0xbb, 0xf2, 0x17, 0x4b,
    0xb7, 0x41, 0x80, 0x64, 0xc0, 0x28, 0x0e, 0x8f, 0x52, 0x77, 0x8e, 0xdb, 0xd2, 0x47, 0xb6, 0x45,
    0xe9, 0x19, 0xc8, 0xe9, 0x8b, 0xc3, 0xdb, 0xc2, 0x91, 0x3f, 0xd7, 0xd7, 0x50, 0xc4, 0x1d, 0x35,
    0x66, 0xf9, 0x57, 0xe4, 0x97, 0x96, 0x0b, 0x09, 0xac, 0xce, 0x92, 0x35, 0x85, 0x9b, 0x02, 0x03,
    0x01, 0x00, 0x01, 0xa3, 0x63, 0x30, 0x61, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d, 0x0e, 0x04, 0x16,
    0x04, 0x14, 0x29, 0xfa, 0xf1, 0xac, 0xcc, 0x4d, 0xd2, 0x4c, 0x96, 0x40, 0x27, 0x75, 0xb6, 0xb0,
    0xe9, 0x32, 0xe5, 0x07, 0xfe, 0x2e, 0x30, 0x1f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04, 0x18, 0x30,
    0x16, 0x80, 0x14, 0x29, 0xfa, 0xf1, 0xac, 0xcc, 0x4d, 0xd2, 0x4c, 0x96, 0x40, 0x27, 0x75, 0xb6,
    0xb0, 0xe9, 0x32, 0xe5, 0x07, 0xfe, 0x2e, 0x30, 0x0f, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01,
    0xff, 0x04, 0x05, 0x30, 0x03, 0x01, 0x01, 0xff, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x1d, 0x0f, 0x01,
    0x01, 0xff, 0x04, 0x04, 0x03, 0x02, 0x02, 0x84, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86,
    0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00, 0x03, 0x81, 0x81, 0x00, 0x4f, 0x72, 0xf3, 0x36, 0x59,
    0x8d, 0x0e, 0xc1, 0xb9, 0x74, 0x5b, 0x31, 0x59, 0xf6, 0xf0, 0x8d, 0x25, 0x49, 0x30, 0x9e, 0xa3,
    0x1c, 0x1c, 0x29, 0xd2, 0x45, 0x2d, 0x20, 0xb9, 0x4d, 0x5f, 0x64, 0xb4, 0xe8, 0x80, 0xc7, 0x78,
    0x7a, 0x9c, 0x39, 0xde, 0xa8, 0xb3, 0xf5, 0xbf, 0x2f, 0x70, 0x5f, 0x47, 0x10, 0x5c, 0xc5, 0xe6,
    0xeb, 0x4d, 0x06, 0x99, 0x61, 0xd2, 0xae, 0x9a, 0x07, 0xff, 0xf7, 0x7c, 0xb8, 0xab, 0xeb, 0x9c,
    0x0f, 0x24, 0x07, 0x5e, 0xb1, 0x7f, 0xba, 0x79, 0x71, 0xfd, 0x4d, 0x5b, 0x9e, 0xdf, 0x14, 0xa9,
    0xfe, 0xdf, 0xed, 0x7c, 0xc0, 0x88, 0x5d, 0xf8, 0xdd, 0x9b, 0x64, 0x32, 0x56, 0xd5, 0x35, 0x9a,
    0xe2, 0x13, 0xf9, 0x8f, 0xce, 0xc1, 0x7c, 0xdc, 0xef, 0xa4, 0xaa, 0xb2, 0x55, 0xc3, 0x83, 0xa9,
    0x2e, 0xfb, 0x5c, 0xf6, 0x62, 0xf5, 0x27, 0x52, 0x17, 0xbe, 0x63,
};

static const uint8_t kAospEcAttestKey[] = {
    0x30, 0x77, 0x02, 0x01, 0x01, 0x04, 0x20, 0x21, 0xe0, 0x86, 0x43, 0x2a, 0x15, 0x19, 0x84, 0x59,
    0xcf, 0x36, 0x3a, 0x50, 0xfc, 0x14, 0xc9, 0xda, 0xad, 0xf9, 0x35, 0xf5, 0x27, 0xc2, 0xdf, 0xd7,
    0x1e, 0x4d, 0x6d, 0xbc, 0x42, 0xe5, 0x44, 0xa0, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d,
    0x03, 0x01, 0x07, 0xa1, 0x44, 0x03, 0x42, 0x00, 0x04, 0xeb, 0x9e, 0x79, 0xf8, 0x42, 0x63, 0x59,
    0xac, 0xcb, 0x2a, 0x91, 0x4c, 0x89, 0x86, 0xcc, 0x70, 0xad, 0x90, 0x66, 0x93, 0x82, 0xa9, 0x73,
    0x26, 0x13, 0xfe, 0xac, 0xcb, 0xf8, 0x21, 0x27, 0x4c, 0x21, 0x74, 0x97, 0x4a, 0x2a, 0xfe, 0xa5,
    0xb9, 0x4d, 0x7f, 0x66, 0xd4, 0xe0, 0x65, 0x10, 0x66, 0x35, 0xbc, 0x53, 0xb7, 0xa0, 0xa3, 0xa6,
    0x71, 0x58, 0x3e, 0xdb, 0x3e, 0x11, 0xae, 0x10, 0x14,
};

static const uint8_t kAospEcAttestCert[] = {
    0x30, 0x82, 0x02, 0x78, 0x30, 0x82, 0x02, 0x1e, 0xa0, 0x03, 0x02, 0x01, 0x02, 0x02, 0x02, 0x10,
    0x01, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02, 0x30, 0x81, 0x98,
    0x31, 0x0b, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13, 0x02, 0x55, 0x53, 0x31, 0x13, 0x30,
    0x11, 0x06, 0x03, 0x55, 0x04, 0x08, 0x0c, 0x0a, 0x43, 0x61, 0x6c, 0x69, 0x66, 0x6f, 0x72, 0x6e,
    0x69, 0x61, 0x31, 0x16, 0x30, 0x14, 0x06, 0x03, 0x55, 0x04, 0x07, 0x0c, 0x0d, 0x4d, 0x6f, 0x75,
    0x6e, 0x74, 0x61, 0x69, 0x6e, 0x20, 0x56, 0x69, 0x65, 0x77, 0x31, 0x15, 0x30, 0x13, 0x06, 0x03,
    0x55, 0x04, 0x0a, 0x0c, 0x0c, 0x47, 0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x2c, 0x20, 0x49, 0x6e, 0x63,
    0x2e, 0x31, 0x10, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x04, 0x0b, 0x0c, 0x07, 0x41, 0x6e, 0x64, 0x72,
    0x6f, 0x69, 0x64, 0x31, 0x33, 0x30, 0x31, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x2a, 0x41, 0x6e,
    0x64, 0x72, 0x6f, 0x69, 0x64, 0x20, 0x4b, 0x65, 0x79, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x20, 0x53,
    0x6f, 0x66, 0x74, 0x77, 0x61, 0x72, 0x65, 0x20, 0x41, 0x74, 0x74, 0x65, 0x73, 0x74, 0x61, 0x74,
    0x69, 0x6f, 0x6e, 0x20, 0x52, 0x6f, 0x6f, 0x74, 0x30, 0x1e, 0x17, 0x0d, 0x31, 0x36, 0x30, 0x31,
    0x31, 0x31, 0x30, 0x30, 0x34, 0x36, 0x30, 0x39, 0x5a, 0x17, 0x0d, 0x32, 0x36, 0x30, 0x31, 0x30,
    0x38, 0x30, 0x30, 0x34, 0x36, 0x30, 0x39, 0x5a, 0x30, 0x81, 0x88, 0x31, 0x0b, 0x30, 0x09, 0x06,
    0x03, 0x55, 0x04, 0x06, 0x13, 0x02, 0x55, 0x53, 0x31, 0x13, 0x30, 0x11, 0x06, 0x03, 0x55, 0x04,
    0x08, 0x0c, 0x0a, 0x43, 0x61, 0x6c, 0x69, 0x66, 0x6f, 0x72, 0x6e, 0x69, 0x61, 0x31, 0x15, 0x30,
    0x13, 0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c, 0x0c, 0x47, 0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x2c, 0x20,
    0x49, 0x6e, 0x63, 0x2e, 0x31, 0x10, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x04, 0x0b, 0x0c, 0x07, 0x41,
    0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x31, 0x3b, 0x30, 0x39, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c,
    0x32, 0x41, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x20, 0x4b, 0x65, 0x79, 0x73, 0x74, 0x6f, 0x72,
    0x65, 0x20, 0x53, 0x6f, 0x66, 0x74, 0x77, 0x61, 0x72, 0x65, 0x20, 0x41, 0x74, 0x74, 0x65, 0x73,
    0x74, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x49, 0x6e, 0x74, 0x65, 0x72, 0x6d, 0x65, 0x64, 0x69,
    0x61, 0x74, 0x65, 0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
    0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00, 0x04, 0xeb, 0x9e,
    0x79, 0xf8, 0x42, 0x63, 0x59, 0xac, 0xcb, 0x2a, 0x91, 0x4c, 0x89, 0x86, 0xcc, 0x70, 0xad, 0x90,
    0x66, 0x93, 0x82, 0xa9, 0x73, 0x26, 0x13, 0xfe, 0xac, 0xcb, 0xf8, 0x21, 0x27, 0x4c, 0x21, 0x74,
    0x97, 0x4a, 0x2a, 0xfe, 0xa5, 0xb9, 0x4d, 0x7f, 0x66, 0xd4, 0xe0, 0x65, 0x10, 0x66, 0x35, 0xbc,
    0x53, 0xb7, 0xa0, 0xa3, 0xa6, 0x71, 0x58, 0x3e, 0xdb, 0x3e, 0x11, 0xae, 0x10, 0x14, 0xa3, 0x66,
    0x30, 0x64, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d, 0x0e, 0x04, 0x16, 0x04, 0x14, 0x3f, 0xfc, 0xac,
    0xd6, 0x1a, 0xb1, 0x3a, 0x9e, 0x81, 0x20, 0xb8, 0xd5, 0x25, 0x1c, 0xc5, 0x65, 0xbb, 0x1e, 0x91,
    0xa9, 0x30, 0x1f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04, 0x18, 0x30, 0x16, 0x80, 0x14, 0xc8, 0xad,
    0xe9, 0x77, 0x4c, 0x45, 0xc3, 0xa3, 0xcf, 0x0d, 0x16, 0x10, 0xe4, 0x79, 0x43, 0x3a, 0x21, 0x5a,
    0x30, 0xcf, 0x30, 0x12, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04, 0x08, 0x30, 0x06,
    0x01, 0x01, 0xff, 0x02, 0x01, 0x00, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x1d, 0x0f, 0x01, 0x01, 0xff,
    0x04, 0x04, 0x03, 0x02, 0x02, 0x84, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04,
    0x03, 0x02, 0x03, 0x48, 0x00, 0x30, 0x45, 0x02, 0x20, 0x4b, 0x8a, 0x9b, 0x7b, 0xee, 0x82, 0xbc,
    0xc0, 0x33, 0x87, 0xae, 0x2f, 0xc0, 0x89, 0x98, 0xb4, 0xdd, 0xc3, 0x8d, 0xab, 0x27, 0x2a, 0x45,
    0x9f, 0x69, 0x0c, 0xc7, 0xc3, 0x92, 0xd4, 0x0f, 0x8e, 0x02, 0x21, 0x00, 0xee, 0xda, 0x01, 0x5d,
    0xb6, 0xf4, 0x32, 0xe9, 0xd4, 0x84, 0x3b, 0x62, 0x4c, 0x94, 0x04, 0xef, 0x3a, 0x7c, 0xcc, 0xbd,
    0x5e, 0xfb, 0x22, 0xbb, 0xe7, 0xfe, 0xb9, 0x77, 0x3f, 0x59, 0x3f, 0xfb,
};

static const uint8_t kAospEcAttestRootCert[] = {
    0x30, 0x82, 0x02, 0x8b, 0x30, 0x82, 0x02, 0x32, 0xa0, 0x03, 0x02, 0x01, 0x02, 0x02, 0x09, 0x00,
    0xa2, 0x05, 0x9e, 0xd1, 0x0e, 0x43, 0x5b, 0x57, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce,
    0x3d, 0x04, 0x03, 0x02, 0x30, 0x81, 0x98, 0x31, 0x0b, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06,
    0x13, 0x02, 0x55, 0x53, 0x31, 0x13, 0x30, 0x11, 0x06, 0x03, 0x55, 0x04, 0x08, 0x0c, 0x0a, 0x43,
    0x61, 0x6c, 0x69, 0x66, 0x6f, 0x72, 0x6e, 0x69, 0x61, 0x31, 0x16, 0x30, 0x14, 0x06, 0x03, 0x55,
    0x04, 0x07, 0x0c, 0x0d, 0x4d, 0x6f, 0x75, 0x6e, 0x74, 0x61, 0x69, 0x6e, 0x20, 0x56, 0x69, 0x65,
    0x77, 0x31, 0x15, 0x30, 0x13, 0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c, 0x0c, 0x47, 0x6f, 0x6f, 0x67,
    0x6c, 0x65, 0x2c, 0x20, 0x49, 0x6e, 0x63, 0x2e, 0x31, 0x10, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x04,
    0x0b, 0x0c, 0x07, 0x41, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x31, 0x33, 0x30, 0x31, 0x06, 0x03,
    0x55, 0x04, 0x03, 0x0c, 0x2a, 0x41, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x20, 0x4b, 0x65, 0x79,
    0x73, 0x74, 0x6f, 0x72, 0x65, 0x20, 0x53, 0x6f, 0x66, 0x74, 0x77, 0x61, 0x72, 0x65, 0x20, 0x41,
    0x74, 0x74, 0x65, 0x73, 0x74, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x52, 0x6f, 0x6f, 0x74, 0x30,
    0x1e, 0x17, 0x0d, 0x31, 0x36, 0x30, 0x31, 0x31, 0x31, 0x30, 0x30, 0x34, 0x33, 0x35, 0x30, 0x5a,
    0x17, 0x0d, 0x33, 0x36, 0x30, 0x31, 0x30, 0x36, 0x30, 0x30, 0x34, 0x33, 0x35, 0x30, 0x5a, 0x30,
    0x81, 0x98, 0x31, 0x0b, 0x30, 0x09, 0x06, 0x03, 0x55, 0x04, 0x06, 0x13, 0x02, 0x55, 0x53, 0x31,
    0x13, 0x30, 0x11, 0x06, 0x03, 0x55, 0x04, 0x08, 0x0c, 0x0a, 0x43, 0x61, 0x6c, 0x69, 0x66, 0x6f,
    0x72, 0x6e, 0x69, 0x61, 0x31, 0x16, 0x30, 0x14, 0x06, 0x03, 0x55, 0x04, 0x07, 0x0c, 0x0d, 0x4d,
    0x6f, 0x75, 0x6e, 0x74, 0x61, 0x69, 0x6e, 0x20, 0x56, 0x69, 0x65, 0x77, 0x31, 0x15, 0x30, 0x13,
    0x06, 0x03, 0x55, 0x04, 0x0a, 0x0c, 0x0c, 0x47, 0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x2c, 0x20, 0x49,
    0x6e, 0x63, 0x2e, 0x31, 0x10, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x04, 0x0b, 0x0c, 0x07, 0x41, 0x6e,
    0x64, 0x72, 0x6f, 0x69, 0x64, 0x31, 0x33, 0x30, 0x31, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x2a,
    0x41, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x20, 0x4b, 0x65, 0x79, 0x73, 0x74, 0x6f, 0x72, 0x65,
    0x20, 0x53, 0x6f, 0x66, 0x74, 0x77, 0x61, 0x72, 0x65, 0x20, 0x41, 0x74, 0x74, 0x65, 0x73, 0x74,
    0x61, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x52, 0x6f, 0x6f, 0x74, 0x30, 0x59, 0x30, 0x13, 0x06, 0x07,
    0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01,
    0x07, 0x03, 0x42, 0x00, 0x04, 0xee, 0x5d, 0x5e, 0xc7, 0xe1, 0xc0, 0xdb, 0x6d, 0x03, 0xa6, 0x7e,
    0xe6, 0xb6, 0x1b, 0xec, 0x4d, 0x6a, 0x5d, 0x6a, 0x68, 0x2e, 0x0f, 0xff, 0x7f, 0x49, 0x0e, 0x7d,
    0x77, 0x1f, 0x44, 0x22, 0x6d, 0xbd, 0xb1, 0xaf, 0xfa, 0x16, 0xcb, 0xc7, 0xad, 0xc5, 0x77, 0xd2,
    0x56, 0x9c, 0xaa, 0xb7, 0xb0, 0x2d, 0x54, 0x01, 0x5d, 0x3e, 0x43, 0x2b, 0x2a, 0x8e, 0xd7, 0x4e,
    0xec, 0x48, 0x75, 0x41, 0xa4, 0xa3, 0x63, 0x30, 0x61, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d, 0x0e,
    0x04, 0x16, 0x04, 0x14, 0xc8, 0xad, 0xe9, 0x77, 0x4c, 0x45, 0xc3, 0xa3, 0xcf, 0x0d, 0x16, 0x10,
    0xe4, 0x79, 0x43, 0x3a, 0x21, 0x5a, 0x30, 0xcf, 0x30, 0x1f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04,
    0x18, 0x30, 0x16, 0x80, 0x14, 0xc8, 0xad, 0xe9, 0x77, 0x4c, 0x45, 0xc3, 0xa3, 0xcf, 0x0d, 0x16,
    0x10, 0xe4, 0x79, 0x43, 0x3a, 0x21, 0x5a, 0x30, 0xcf, 0x30, 0x0f, 0x06, 0x03, 0x55, 0x1d, 0x13,
    0x01, 0x01, 0xff, 0x04, 0x05, 0x30, 0x03, 0x01, 0x01, 0xff, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x1d,
    0x0f, 0x01, 0x01, 0xff, 0x04, 0x04, 0x03, 0x02, 0x02, 0x84, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86,
    0x48, 0xce, 0x3d, 0x04, 0x03, 0x02, 0x03, 0x47, 0x00, 0x30, 0x44, 0x02, 0x20, 0x35, 0x21, 0xa3,
    0xef, 0x8b, 0x34, 0x46, 0x1e, 0x9c, 0xd5, 0x60, 0xf3, 0x1d, 0x58, 0x89, 0x20, 0x6a, 0xdc, 0xa3,
    0x65, 0x41, 0xf6, 0x0d, 0x9e, 0xce, 0x8a, 0x19, 0x8c, 0x66, 0x48, 0x60, 0x7b, 0x02, 0x20, 0x4d,
    0x0b, 0xf3, 0x51, 0xd9, 0x30, 0x7c, 0x7d, 0x5b, 0xda, 0x35, 0x34, 0x1d, 0xa8, 0x47, 0x1b, 0x63,
    0xa5, 0x85, 0x65, 0x3c, 0xad, 0x4f, 0x24, 0xa7, 0xe7, 0x4d, 0xaf, 0x41, 0x7d, 0xf1, 0xbf,
};

static bool get_aosp_sw_attestation_issuer(uint32_t algorithm, EVP_PKEY **sign_key_out,
                                           X509 **sign_cert_out, const uint8_t **inter_der_out,
                                           size_t *inter_len_out, const uint8_t **root_der_out,
                                           size_t *root_len_out) {
  static std::mutex s_mu;
  static EVP_PKEY *s_ec_key = nullptr;
  static X509 *s_ec_cert = nullptr;
  static EVP_PKEY *s_rsa_key = nullptr;
  static X509 *s_rsa_cert = nullptr;

  std::lock_guard<std::mutex> g(s_mu);
  if (algorithm == KM_ALGORITHM_EC) {
    if (!s_ec_key) {
      const unsigned char *kp = kAospEcAttestKey;
      s_ec_key = d2i_PrivateKey(EVP_PKEY_EC, nullptr, &kp, sizeof(kAospEcAttestKey));
    }
    if (!s_ec_cert) {
      const unsigned char *cp = kAospEcAttestCert;
      s_ec_cert = d2i_X509(nullptr, &cp, sizeof(kAospEcAttestCert));
    }
    if (!s_ec_key || !s_ec_cert) return false;
    *sign_key_out = s_ec_key;
    *sign_cert_out = s_ec_cert;
    *inter_der_out = kAospEcAttestCert;
    *inter_len_out = sizeof(kAospEcAttestCert);
    *root_der_out = kAospEcAttestRootCert;
    *root_len_out = sizeof(kAospEcAttestRootCert);
    return true;
  }
  if (algorithm == KM_ALGORITHM_RSA) {
    if (!s_rsa_key) {
      const unsigned char *kp = kAospRsaAttestKey;
      s_rsa_key = d2i_PrivateKey(EVP_PKEY_RSA, nullptr, &kp, sizeof(kAospRsaAttestKey));
    }
    if (!s_rsa_cert) {
      const unsigned char *cp = kAospRsaAttestCert;
      s_rsa_cert = d2i_X509(nullptr, &cp, sizeof(kAospRsaAttestCert));
    }
    if (!s_rsa_key || !s_rsa_cert) return false;
    *sign_key_out = s_rsa_key;
    *sign_cert_out = s_rsa_cert;
    *inter_der_out = kAospRsaAttestCert;
    *inter_len_out = sizeof(kAospRsaAttestCert);
    *root_der_out = kAospRsaAttestRootCert;
    *root_len_out = sizeof(kAospRsaAttestRootCert);
    return true;
  }
  return false;
}

JNIEXPORT jobjectArray JNICALL Java_SdKeystoreService_nativeAttestKey(
    JNIEnv *env, jclass, jstring jalias, jintArray jtags, jlongArray jnums, jobjectArray jblobs,
    jintArray jrc_out) {
  auto set_rc = [&](int32_t rc) {
    if (jrc_out && env->GetArrayLength(jrc_out) >= 1) {
      jint v = rc;
      env->SetIntArrayRegion(jrc_out, 0, 1, &v);
    }
  };
  std::string alias = jstr_to_std(env, jalias);
  auto params = parse_tag_arrays(env, jtags, jnums, jblobs);
  std::vector<uint8_t> challenge;
  if (!get_first_bytes(params, KM_TAG_ATTESTATION_CHALLENGE, &challenge) ||
      challenge.size() > 128) {
    set_rc(KM_ERROR_INVALID_ARGUMENT);
    return nullptr;
  }
  if (has_device_id_attestation_tag(params)) {
    set_rc(KM_ERROR_CANNOT_ATTEST_IDS);
    return nullptr;
  }
  std::vector<uint8_t> app_id;
  (void)get_first_bytes(params, KM_TAG_ATTESTATION_APPLICATION_ID, &app_id);

  KeyRecord rec;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    int32_t rc = load_key_record_locked(alias, &rec);
    if (rc != KS_NO_ERROR) {
      set_rc(rc);
      return nullptr;
    }
  }
  if (rec.algorithm != KM_ALGORITHM_RSA && rec.algorithm != KM_ALGORITHM_EC) {
    set_rc(KM_ERROR_INCOMPATIBLE_PURPOSE);
    return nullptr;
  }

  EVP_PKEY *subject_key = pkcs8_to_pkey(rec.material);
  if (!subject_key) {
    set_rc(KM_ERROR_INVALID_KEY_BLOB);
    return nullptr;
  }

  EVP_PKEY *ca_key = nullptr;
  X509 *ca_cert = nullptr;
  const uint8_t *inter_der = nullptr;
  size_t inter_len = 0;
  const uint8_t *root_der = nullptr;
  size_t root_len = 0;
  if (!get_aosp_sw_attestation_issuer(rec.algorithm, &ca_key, &ca_cert, &inter_der, &inter_len,
                                      &root_der, &root_len)) {
    EVP_PKEY_free(subject_key);
    set_rc(KS_SYSTEM_ERROR);
    return nullptr;
  }

  X509 *leaf = X509_new();
  if (!leaf) {
    EVP_PKEY_free(subject_key);
    set_rc(KS_SYSTEM_ERROR);
    return nullptr;
  }
  X509_set_version(leaf, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(leaf), 1);

  int64_t active_ms = 0;
  (void)get_first_num(rec.sw_enforced, KM_TAG_ACTIVE_DATETIME, &active_ms);
  time_t not_before_sec =
      active_ms > 0 ? static_cast<time_t>(active_ms / 1000) : static_cast<time_t>(0);
  ASN1_TIME_set(X509_getm_notBefore(leaf), not_before_sec);

  int64_t usage_exp_ms = 0;
  time_t not_after_sec = static_cast<time_t>(0xFFFFFFFFULL);
  if (get_first_num(rec.sw_enforced, KM_TAG_USAGE_EXPIRE_DATETIME, &usage_exp_ms) &&
      usage_exp_ms > 0) {
    uint64_t sec = static_cast<uint64_t>(usage_exp_ms) / 1000ULL;
    if (sec < 0xFFFFFFFFULL) not_after_sec = static_cast<time_t>(sec);
  }
  ASN1_TIME_set(X509_getm_notAfter(leaf), not_after_sec);

  X509_set_pubkey(leaf, subject_key);

  X509_NAME *subj = X509_get_subject_name(leaf);
  X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC,
                             reinterpret_cast<const unsigned char *>("Android Keystore Key"),
                             -1, -1, 0);
  X509_set_issuer_name(leaf, X509_get_subject_name(ca_cert));

  X509V3_CTX v3ctx;
  X509V3_set_ctx_nodb(&v3ctx);
  X509V3_set_ctx(&v3ctx, ca_cert, leaf, nullptr, nullptr, 0);

  std::string ku_str;
  if (has_enum_val(rec.sw_enforced, KM_TAG_PURPOSE, KM_PURPOSE_SIGN) ||
      has_enum_val(rec.sw_enforced, KM_TAG_PURPOSE, KM_PURPOSE_VERIFY)) {
    ku_str = "digitalSignature";
  }
  if (has_enum_val(rec.sw_enforced, KM_TAG_PURPOSE, KM_PURPOSE_ENCRYPT) ||
      has_enum_val(rec.sw_enforced, KM_TAG_PURPOSE, KM_PURPOSE_DECRYPT)) {
    if (!ku_str.empty()) ku_str += ",";
    ku_str += "keyEncipherment,dataEncipherment";
  }
  if (!ku_str.empty()) {
    if (X509_EXTENSION *ku =
            X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_key_usage, ku_str.c_str())) {
      X509_add_ext(leaf, ku, -1);
      X509_EXTENSION_free(ku);
    }
  }

  auto kd_der = build_key_description_der(rec, challenge, app_id);
  ASN1_OBJECT *oid = OBJ_txt2obj("1.3.6.1.4.1.11129.2.1.17", 1);
  ASN1_OCTET_STRING *oct = ASN1_OCTET_STRING_new();
  bool ext_ok = oid && oct &&
                ASN1_OCTET_STRING_set(oct, kd_der.data(), static_cast<int>(kd_der.size())) == 1;
  if (ext_ok) {
    X509_EXTENSION *ext = X509_EXTENSION_create_by_OBJ(nullptr, oid, 0, oct);
    if (ext) {
      X509_add_ext(leaf, ext, -1);
      X509_EXTENSION_free(ext);
    } else {
      ext_ok = false;
    }
  }
  if (oct) ASN1_OCTET_STRING_free(oct);
  if (oid) ASN1_OBJECT_free(oid);

  if (ext_ok) {
    if (X509_EXTENSION *akid = X509V3_EXT_conf_nid(nullptr, &v3ctx,
                                                   NID_authority_key_identifier, "keyid:always")) {
      X509_add_ext(leaf, akid, -1);
      X509_EXTENSION_free(akid);
    }
  }

  std::vector<uint8_t> leaf_der;
  bool signed_ok = ext_ok && X509_sign(leaf, ca_key, EVP_sha256()) > 0 &&
                   x509_to_der(leaf, leaf_der);
  X509_free(leaf);
  EVP_PKEY_free(subject_key);

  if (!signed_ok) {
    set_rc(KS_SYSTEM_ERROR);
    return nullptr;
  }

  jclass ba_cls = env->FindClass("[B");
  jobjectArray arr = ba_cls ? env->NewObjectArray(3, ba_cls, nullptr) : nullptr;
  if (!arr) {
    set_rc(KS_SYSTEM_ERROR);
    return nullptr;
  }
  jbyteArray jleaf = vec_to_jbytes(env, leaf_der);
  jbyteArray jinter =
      vec_to_jbytes(env, std::vector<uint8_t>(inter_der, inter_der + inter_len));
  jbyteArray jroot =
      vec_to_jbytes(env, std::vector<uint8_t>(root_der, root_der + root_len));
  env->SetObjectArrayElement(arr, 0, jleaf);
  env->SetObjectArrayElement(arr, 1, jinter);
  env->SetObjectArrayElement(arr, 2, jroot);
  if (jleaf) env->DeleteLocalRef(jleaf);
  if (jinter) env->DeleteLocalRef(jinter);
  if (jroot) env->DeleteLocalRef(jroot);
  env->DeleteLocalRef(ba_cls);
  set_rc(KS_NO_ERROR);
  return arr;
}

} // extern "C"
