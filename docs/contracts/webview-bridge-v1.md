# Cross-Process Contract: WebView Bridge (`sdwebview-host` / `sdwebviewd` / `SDWV`)

- **Contract-ID**: `webview-bridge-v1`
- **Version**: `1`
- **Status**: `active`
- **Owners**: `native/webview/qt-helper/sdwebviewd.cpp`, `native/webview/qt-helper/native-host.cpp`, `native/window/sdwebview-dmabuf.c`, `scripts/device/SdWebEngine.java`, `scripts/device/SdWebViewProvider.java`
- **Tests**: `native/window/tests/check-webview-zero-readback.py`, `scripts/runtime/tests/test-webview-shm.py`, `scripts/runtime/tests/test-webview-geometry-vm.py`

## 1. Process Isolation & Environment Boundary

- Qt5 + WPEWebKit (`sdwebviewd`) run strictly outside the ART/Bionic process, launched by the trusted native wrapper `sdwebview-host` (`PR_SET_PDEATHSIG=SIGTERM`, `LD_PRELOAD`/`LD_LIBRARY_PATH` sanitized from `webview-host-env.json`, `HOME` pinned to the owning app's private profile).
- `sdwebviewd` immediately calls `unsetenv("WAYLAND_SOCKET")` after `QGuiApplication` initialization so child `WPEWebProcess` never inherits the host proxy socket.

## 2. Control Framing (`stdin` / `protocolFd`)

- Big-endian `uint32` length prefix + UTF-8 JSON object + optional raw pixel bytes (`format == "rgba8888"` only).
- Hard bounds:
  - `MAX_COMMAND_BYTES = 16 MiB - 4`
  - `MAX_HOST_WIDTH = 2160`, `MAX_HOST_HEIGHT = 4096`, `MAX_FRAME_BYTES = 2160 * 4096 * 4`
  - `SHM_SLOT_COUNT = 3` (private `0600`, `O_NOFOLLOW`, same-UID backing file)
- Multiplexing (`protocol: 2`, `multiplex_capable: true`): optional `"view": int` routes commands/events across multiple `WebViewSession`s inside one shared `sdwebviewd` + single `WPENetworkProcess` (`create_view` / `destroy_view`), remaining 100% compatible with `protocol: 1` single-view helpers.

## 3. Transport Degradation State Machine & `SDWV` v1 Wire Spec

1. **Path A (`dmabuf`)**: Mesa `EGL_MESA_image_dma_buf_export` -> `AF_UNIX` `0600` (`SO_PEERCRED` same-UID) socket `$XDG_RUNTIME_DIR/saildroid/wv-frame-<pid>.sock`. Fixed `struct sdwv_msg` (`magic = 'SDWV'`, `version = 1`, `n_planes <= 4`, `SCM_RIGHTS` plane FDs) -> `zwp_linux_dmabuf_v1` `wl_subsurface` + `wp_viewport` + optional `sdsyncobj`; `wl_buffer.release` sends `SDWV_MSG_RELEASE(view_id, seq)`.
2. **Path B (`subsurface`)**: Non-DMA-BUF / libhybris devices connect `sdwebviewd` via `sdwlproxy` `SD_WL_PROXY_MODE_WEBVIEW` and swap directly into a host-positioned `wl_subsurface` (zero `glReadPixels`, zero CPU copy).
3. **Fallback (`shm3` / `pipe`)**: Triggered automatically on runtime export/GL failure, `SAILDROID_WEBVIEW_MODE=shm3`, rotation `!= 0`, or Android overlay/Dialog/IME detection (`{"op":"transport","mode":"shm3"}`).
4. **On-Demand Cover Snapshot**: `{"op":"snapshot"}` emits one `shm_rgba8888` frame (`"snapshot": true`) without leaving zero-readback mode.
5. **Lifecycle Safety**: Consumer stall watchdog (`15 s`) prevents dead ART consumers from pinning `sdwebviewd`; `destroy` removes the subsurface and unlinks private SHM files.
