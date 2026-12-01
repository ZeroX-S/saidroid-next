#ifndef ART_RUNTIME_SAILDROID_VDEX_TRIES_INDEX_H_
#define ART_RUNTIME_SAILDROID_VDEX_TRIES_INDEX_H_

#include <cstddef>
#include <cstdint>
#include <string>

namespace art {
class DexFile;
class OatFile;

namespace saildroid_vdex_tries {

struct __attribute__((visibility("hidden"))) MethodOffset {
  uint32_t method;
  uint32_t code;
};

struct DexView {
  const MethodOffset* offsets = nullptr;
  size_t count = 0;
  bool enabled = false;
  bool audit = false;
  __attribute__((visibility("hidden"))) bool Contains(uint32_t method, uint32_t code) const;
};

// Binding is made from the very descriptor passed to ART's read-only mmap.
__attribute__((visibility("hidden"))) bool MatchesPath(const std::string& path);
__attribute__((visibility("hidden"))) bool MatchesBacking(int fd);
__attribute__((visibility("hidden"))) void Bind(const OatFile* owner, int fd);
__attribute__((visibility("hidden"))) void Unbind(const OatFile* owner);
__attribute__((visibility("hidden"))) bool HasBindings();
__attribute__((visibility("hidden"))) DexView ForDex(const DexFile& dex_file);
__attribute__((visibility("hidden"))) bool AuditEnabled();
__attribute__((visibility("hidden"))) void ReportFirstSkip();

}  // namespace saildroid_vdex_tries
}  // namespace art
#endif
