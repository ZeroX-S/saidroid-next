#include "saildroid_vdex_tries_index.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#include "base/logging.h"
#include "dex/dex_file.h"
#include "oat_file.h"
#include "vdex_file.h"

namespace art::saildroid_vdex_tries {
namespace {

constexpr char kDirectory[] = "saildroid-vdex-tries";
constexpr char kMagic[] = "SDTRI030";
constexpr size_t kMaxBindingBytes = 512 * 1024;
constexpr uint32_t kEnabled = 1;
constexpr uint32_t kAudit = 2;

class FileDescriptor {
 public:
  explicit FileDescriptor(int fd) : fd_(fd) {}
  ~FileDescriptor() { if (fd_ >= 0) close(fd_); }
  int Get() const { return fd_; }
  int Release() { int fd = fd_; fd_ = -1; return fd; }
  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;

 private:
  int fd_;
};

struct BackingIdentity {
  uint64_t device;
  uint64_t inode;
  uint64_t bytes;
  uint64_t mtime_s;
  uint64_t mtime_ns;
  uint64_t ctime_s;
  uint64_t ctime_ns;
  bool Matches(const struct stat& st) const {
    return S_ISREG(st.st_mode) && st.st_uid == 0 && (st.st_mode & 0222) == 0 &&
           static_cast<uint64_t>(st.st_dev) == device &&
           static_cast<uint64_t>(st.st_ino) == inode &&
           st.st_size >= 0 && static_cast<uint64_t>(st.st_size) == bytes &&
           static_cast<uint64_t>(st.st_mtim.tv_sec) == mtime_s &&
           static_cast<uint64_t>(st.st_mtim.tv_nsec) == mtime_ns &&
           static_cast<uint64_t>(st.st_ctim.tv_sec) == ctime_s &&
           static_cast<uint64_t>(st.st_ctim.tv_nsec) == ctime_ns;
  }
};

struct DexSlot {
  uint32_t start;
  uint32_t bytes;
  uint32_t location_checksum;
  uint32_t method_ids;
  std::vector<MethodOffset> offsets;
};

struct Index {
  BackingIdentity backing;
  uint32_t flags;
  std::string cache_path;
  std::vector<DexSlot> slots;
  // The descriptor pins the freshly created, root-owned backing inode until
  // process exit. The provisioner verified its full SHA-256 before publication.
  int pinned_fd = -1;
};

class Reader {
 public:
  Reader(const uint8_t* data, size_t size) : data_(data), count_(size) {}
  bool Skip(size_t count) {
    if (count > count_) return false;
    data_ += count;
    count_ -= count;
    return true;
  }
  template <typename T> bool Read(T* value) {
    if (sizeof(T) > count_) return false;
    T number = 0;
    for (size_t i = 0; i < sizeof(T); ++i) number |= static_cast<T>(data_[i]) << (8 * i);
    *value = number;
    return Skip(sizeof(T));
  }
  bool ReadPath(std::string* value) {
    uint32_t size;
    if (!Read(&size) || size == 0 || size > 4096 || size > count_ ||
        data_[0] != '/' || std::memchr(data_, '\0', size) != nullptr) {
      return false;
    }
    value->assign(reinterpret_cast<const char*>(data_), size);
    return Skip(size);
  }
  bool Empty() const { return count_ == 0; }

 private:
  const uint8_t* data_;
  size_t count_;
};

bool TrustedDirectory(int fd) {
  struct stat st;
  return fd >= 0 && fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
         st.st_uid == 0 && (st.st_mode & 0022) == 0;
}

bool ReadBinding(int fd, std::vector<uint8_t>* contents) {
  struct stat before, after;
  if (fd < 0 || fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) ||
      before.st_uid != 0 || (before.st_mode & 0222) != 0 ||
      before.st_size < 108 || static_cast<uint64_t>(before.st_size) > kMaxBindingBytes) {
    return false;
  }
  contents->resize(before.st_size);
  size_t off = 0;
  while (off < contents->size()) {
    ssize_t n = read(fd, contents->data() + off, contents->size() - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return fstat(fd, &after) == 0 && before.st_size == after.st_size &&
         before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
         before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
}

const Index* Load() {
  FileDescriptor run(open("/run", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!TrustedDirectory(run.Get())) return nullptr;
  FileDescriptor directory(openat(run.Get(), kDirectory,
                                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!TrustedDirectory(directory.Get())) return nullptr;
  FileDescriptor metadata(openat(directory.Get(), "binding.bin",
                                 O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
  std::vector<uint8_t> contents;
  if (!ReadBinding(metadata.Get(), &contents) ||
      std::memcmp(contents.data(), kMagic, sizeof(kMagic) - 1) != 0) {
    return nullptr;
  }
  const size_t payload = contents.size() - 4;
  Reader checksum(contents.data() + payload, 4);
  uint32_t expected_crc;
  if (!checksum.Read(&expected_crc) ||
      crc32(0, contents.data(), payload) != expected_crc) {
    return nullptr;
  }
  Reader reader(contents.data(), payload);
  uint32_t version;
  uint32_t slot_count;
  auto index = std::make_unique<Index>();
  if (!reader.Skip(sizeof(kMagic) - 1) || !reader.Read(&version) || version != 1 ||
      !reader.Read(&index->flags) || (index->flags & ~(kEnabled | kAudit)) != 0 ||
      !reader.Read(&slot_count) || slot_count == 0 || slot_count > 256) {
    return nullptr;
  }
  auto& id = index->backing;
  if (!reader.Read(&id.device) || !reader.Read(&id.inode) || !reader.Read(&id.bytes) ||
      id.bytes == 0 || id.bytes > std::numeric_limits<uint32_t>::max() ||
      !reader.Read(&id.mtime_s) || !reader.Read(&id.mtime_ns) ||
      !reader.Read(&id.ctime_s) || !reader.Read(&id.ctime_ns) ||
      id.mtime_ns >= 1000000000 || id.ctime_ns >= 1000000000 ||
      // The provisioning record retains the offline VDEX SHA-256 for audit.
      !reader.Skip(32) || !reader.ReadPath(&index->cache_path)) {
    return nullptr;
  }
  uint64_t previous_dex_end = 0;
  for (uint32_t i = 0; i < slot_count; ++i) {
    DexSlot slot;
    uint32_t entries;
    if (!reader.Read(&slot.start) || !reader.Read(&slot.bytes) ||
        !reader.Read(&slot.location_checksum) || !reader.Read(&slot.method_ids) ||
        !reader.Read(&entries) || slot.start == 0 || slot.start % 4 != 0 ||
        slot.start < previous_dex_end || slot.bytes < 112 ||
        static_cast<uint64_t>(slot.start) + slot.bytes > id.bytes ||
        slot.method_ids == 0 || slot.method_ids > 65536 ||
        entries == 0 || entries > slot.method_ids || entries > kMaxBindingBytes / 8) {
      return nullptr;
    }
    previous_dex_end = static_cast<uint64_t>(slot.start) + slot.bytes;
    slot.offsets.reserve(entries);
    for (uint32_t j = 0; j < entries; ++j) {
      MethodOffset entry;
      if (!reader.Read(&entry.method) || !reader.Read(&entry.code) ||
          entry.method >= slot.method_ids ||
          (!slot.offsets.empty() && entry.method <= slot.offsets.back().method) ||
          entry.code == 0 || entry.code % 4 != 0 || entry.code > slot.bytes - 16) {
        return nullptr;
      }
      slot.offsets.push_back(entry);
    }
    index->slots.push_back(std::move(slot));
  }
  if (!reader.Empty()) return nullptr;
  FileDescriptor home(open("/home", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!TrustedDirectory(home.Get())) return nullptr;
  FileDescriptor storage(openat(home.Get(), ".saildroid-vdex-tries",
                               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!TrustedDirectory(storage.Get())) return nullptr;
  FileDescriptor backing(openat(storage.Get(), "backing.vdex",
                                O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
  struct stat actual;
  if (backing.Get() < 0 || fstat(backing.Get(), &actual) != 0 || !id.Matches(actual)) {
    return nullptr;
  }
  index->pinned_fd = backing.Release();
  return index.release();
}

const Index* Profile() {
  static const Index* const index = Load();
  return index;
}

struct Mapping {
  const OatFile* owner;
  const VdexFile* vdex;
  uintptr_t begin;
  size_t size;
};

struct LiveMappings {
  std::mutex mutex;
  std::vector<Mapping> mappings;
};
std::atomic<bool> have_mappings{false};
std::atomic<bool> reported_skip{false};

LiveMappings& Mappings() {
  static LiveMappings* const mappings = new LiveMappings();
  return *mappings;
}

}  // namespace

bool DexView::Contains(uint32_t method, uint32_t code) const {
  if (!enabled || count == 0 || code == 0) return false;
  const MethodOffset* end = offsets + count;
  const MethodOffset* e = std::lower_bound(offsets, end, method,
      [](const MethodOffset& entry, uint32_t index) { return entry.method < index; });
  return e != end && e->method == method && e->code == code;
}

bool MatchesPath(const std::string& path) {
  const Index* index = Profile();
  return index != nullptr && index->cache_path == path;
}

bool MatchesBacking(int fd) {
  const Index* index = Profile();
  struct stat actual;
  return index != nullptr && fd >= 0 && fstat(fd, &actual) == 0 &&
         index->backing.Matches(actual);
}

void Bind(const OatFile* owner, int fd) {
  const Index* index = Profile();
  struct stat actual;
  const VdexFile* vdex = owner->GetVdexFile();
  if (index == nullptr || vdex == nullptr || !vdex->IsValid() ||
      vdex->Size() != index->backing.bytes || fstat(fd, &actual) != 0 ||
      !index->backing.Matches(actual)) {
    return;
  }
  LiveMappings& state = Mappings();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.mappings.size() >= 8) return;
  state.mappings.push_back({owner, vdex, reinterpret_cast<uintptr_t>(vdex->Begin()), vdex->Size()});
  have_mappings.store(true, std::memory_order_release);
  LOG(INFO) << "SD_VDEX_TRIES=bound|enabled=" << ((index->flags & kEnabled) != 0);
}

void Unbind(const OatFile* owner) {
  if (!have_mappings.load(std::memory_order_acquire)) return;
  LiveMappings& state = Mappings();
  std::lock_guard<std::mutex> lock(state.mutex);
  auto& maps = state.mappings;
  maps.erase(std::remove_if(maps.begin(), maps.end(),
      [owner](const Mapping& entry) { return entry.owner == owner; }), maps.end());
  have_mappings.store(!maps.empty(), std::memory_order_release);
}

DexView ForDex(const DexFile& dex_file) {
  if (!have_mappings.load(std::memory_order_acquire)) return {};
  const OatDexFile* oat_dex = dex_file.GetOatDexFile();
  if (oat_dex == nullptr || dex_file.IsCompactDexFile() ||
      dex_file.DataBegin() != dex_file.Begin() ||
      oat_dex->GetDexFilePointer() != dex_file.Begin()) {
    return {};
  }
  const OatFile* oat = oat_dex->GetOatFile();
  if (oat == nullptr || !oat->ContainsDexCode()) return {};
  LiveMappings& state = Mappings();
  std::lock_guard<std::mutex> lock(state.mutex);
  for (const Mapping& entry : state.mappings) {
    if (entry.owner != oat || oat->GetVdexFile() != entry.vdex) continue;
    const uintptr_t begin = reinterpret_cast<uintptr_t>(dex_file.Begin());
    if (begin < entry.begin || begin - entry.begin >= entry.size ||
        dex_file.Size() > entry.size - (begin - entry.begin)) {
      return {};
    }
    const Index* index = Profile();
    const uintptr_t offset = begin - entry.begin;
    const auto slot = std::lower_bound(index->slots.begin(), index->slots.end(), offset,
        [](const DexSlot& item, uintptr_t value) { return item.start < value; });
    if (slot == index->slots.end() || slot->start != offset ||
        slot->bytes != dex_file.Size() || slot->method_ids != dex_file.NumMethodIds() ||
        slot->location_checksum != dex_file.GetLocationChecksum()) {
      return {};
    }
    return {slot->offsets.data(), slot->offsets.size(), (index->flags & kEnabled) != 0,
            (index->flags & kAudit) != 0};
  }
  return {};
}

bool HasBindings() {
  return have_mappings.load(std::memory_order_acquire);
}

bool AuditEnabled() {
  const Index* index = Profile();
  return index != nullptr && (index->flags & kAudit) != 0;
}

void ReportFirstSkip() {
  if (!reported_skip.load(std::memory_order_relaxed) &&
      !reported_skip.exchange(true, std::memory_order_relaxed)) {
    LOG(INFO) << "SD_VDEX_TRIES=skip";
  }
}

}  // namespace art::saildroid_vdex_tries
