# Cross-Process Contract: Multi-Format Bidirectional Clipboard (v2)

- **Contract-ID**: `clipboard-v2`
- **Version**: `2`
- **Status**: `active`
- **Owners**: `native/window/sdclipboard.c`, `native/window/sdclipboard.h`, `scripts/device/SdClipboard.java`, `scripts/device/SdClipboardProvider.java`, `native/host/host-manager.cpp`
- **Tests**: `scripts/device/tests/check-clipboard.py`, `native/host/tests/run-vm.sh`, `native/window/tests/test-wayland-headless.py`

## 1. Transports & Precedence

- **Primary (Windowed)**: Wayland `wl_data_device_manager` / `wl_data_device` (`sdclipboard.c`) with single-generation joint reads of text, HTML, `text/uri-list`, and binary image offers.
- **Fallback (Windowless / Cross-Process)**: `org.saildroid.HostManager1` session cache (`ClipboardPut`/`ClipboardGet` for text/HTML; `ClipboardPutMedia`/`ClipboardGetMedia` over D-Bus `GUnixFDList` + sealed `memfd_create` for binary image payloads).

## 2. MIME Priority & Size Budgets

- Image offer priority: `image/png` > `image/jpeg` > `image/webp` (strict MIME allowlist; arbitrary binary MIME types are rejected).
- Text/HTML offer priority: `text/plain;charset=utf-8`, `text/plain`, `UTF8_STRING`, `text/html`, `text/uri-list`.
- Size ceilings:
  - Text / HTML / URI-list: **1 MiB** (`1048576` bytes UTF-8).
  - Binary image media: **16 MiB** default (`SAILDROID_MAX_CLIP_MEDIA_BYTES`, clamped to `[64 KiB, 64 MiB]`).

## 3. Token, Storage & Privacy Security Invariants

1. **Focus Gate**: Reading host clipboard text or media via `HostManager1` requires the calling package to own the active focused foreground window (`caller_focused == true`).
2. **Private Backing Files**: Received host images are persisted atomically to `$XDG_RUNTIME_DIR/saildroid/clip/` with mode `0600`; symlinks and paths escaping the canonical clip root are rejected.
3. **Unguessable Tokens & Rolling Retention**: `SdClipboardProvider` (`content://org.saildroid.clipboard/item/<32-hex-token>`) generates 128-bit `SecureRandom` tokens, permits read-only (`"r"`) `openFile()` only, fails closed on unknown/expired tokens, and retains at most **4** recent items while unlinking evicted files.
4. **Echo / Self-Loop Suppression**: Android-exported Wayland offers advertise the marker MIME `application/x-saildroid-clip;` so the owning process never re-imports its own selection.
5. **Clear Propagation**: Clearing the primary clip (`seq = 0`) clears both the Wayland selection and `HostManager1` text + media caches.
