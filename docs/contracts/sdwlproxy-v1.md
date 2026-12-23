# Cross-Process Contract: `sdwlproxy` Wayland Multiplexing Proxy

- **Contract-ID**: `sdwlproxy-v1`
- **Version**: `1`
- **Status**: `active`
- **Owners**: `native/window/sdwlproxy.h`, `native/window/sdwlproxy.c`, `native/window/sdwindow.c`
- **Tests**: `native/window/tests/test-wl-proxy.py`, `native/window/tests/test-wayland-headless.py`

## 1. Purpose & Trust Boundary

`sdwlproxy` runs in-process inside the primary Android application host (`client 0`) and multiplexes one upstream Lipstick/Wayland connection across same-UID child processes (Activity subprocesses in `MODE_EMBEDDED` and isolated WebView renderers in `MODE_WEBVIEW`), keeping a single Lipstick top-level window per Android application task.

## 2. Socket & Authentication

- Path: `$XDG_RUNTIME_DIR/saildroid/wl-embed-<pid>.sock` (UNIX `SOCK_STREAM`, file mode `0600`).
- Every accepted peer is verified via `SO_PEERCRED`; connections with `cred.uid != getuid()` are rejected immediately.

## 3. Binary Handshake (`SDWL` v1)

| Mode | Value | Length | Wire Layout (little-endian) |
|---|---:|---:|---|
| `SD_WL_PROXY_MODE_EMBEDDED` | `1` | 8 bytes | `'S','D','W','L', ver=1, mode=1, 0, 0` |
| `SD_WL_PROXY_MODE_WEBVIEW` | `2` | 12 bytes | `'S','D','W','L', ver=1, mode=2, 0, 0, uint32 view_id` |

Invalid magic, unsupported version, or unknown mode immediately closes the client socket.

## 4. Resource Limits & Framing Bounds

- Maximum concurrent clients: `SDWL_MAX_CLIENTS = 32`
- Maximum concurrent touch routes: `SDWL_MAX_TOUCHES = 64`
- Maximum ancillary FDs per Wayland message (`SCM_RIGHTS`): `SDWL_MAX_FDS_PER_MSG = 64`
- Per-child TX queue ceiling: `SDWL_CHILD_TX_LIMIT = 8 MiB`
- Maximum tracked WebView layouts: `SDWL_MAX_WEBVIEWS = 16`

## 5. Protocol & Security Invariants

1. **Global Allowlist**: Only globals in `s_known_globals[]` with `child_allow == 1` may be bound by child clients (`wl_data_device_manager` is denied to children).
2. **Client-0 Role Protection**: Upstream `wl_shell_surface`, `xdg_surface`, `xdg_toplevel`, and `qt_extended_surface` belong exclusively to client 0. Child bindings to shell/seat/qt-surface-extension are virtualized (`VIRT_*`).
3. **Depth-1 Subsurface Flattening**: Child subsurfaces parented to a child root are reparented directly onto client 0's `host_surf_up_id` to satisfy Lipstick's single-level subsurface compositing semantics.
4. **Mode-Specific Semantics**:
   - `MODE_EMBEDDED`: Child receives virtual seat capabilities, orientation delegation, and focus only while mapped and `embed_above == 1`. On crash/disconnect, all upstream child objects are reaped in dependency order and focus returns to client 0.
   - `MODE_WEBVIEW`: Virtual `wl_seat` always advertises `caps = 0` (never steals touch/keyboard focus). The child's WebView `wl_surface` is wrapped in an empty-input-region `wl_subsurface` under `host_surf_up_id` whose `(x, y, visible)` geometry is exclusively host-controlled (`sd_wl_proxy_set_webview_layout`); hidden/overlaid views park offscreen (`-4*host_w, -4*host_h`).
5. **Version Clamping**: Child `wl_registry.bind` versions are clamped to `known_max_ver(kg)` and requests with `since > bound->version` are rejected.
