# Cross-Process Contract: Maliit IME Bridge (`sdmaliit` / `SdInputMethods`)

- **Contract-ID**: `ime-maliit-v1`
- **Version**: `1`
- **Status**: `active`
- **Owners**: `native/ime/sdmaliit.c`, `native/ime/maliit-bounds.h`, `native/ime/maliit-endpoint.h`, `scripts/device/SdMaliit.java`, `scripts/device/SdInputMethods.java`
- **Tests**: `native/ime/tests/check-projection.sh`, `native/ime/tests/check-maliit-contract.py`

## 1. Peer Endpoint & Projection Isolation

- Phone mode connects strictly to `$XDG_RUNTIME_DIR/maliit-server/dbus-socket`.
- Car/SailPlay projection mode (`SAILDROID_PROJECTION=1` or `SAILDROID_WAYLAND_DISPLAY` set) pins exclusively to `$XDG_RUNTIME_DIR/sailplay-maliit-server/socket`, ignoring any inherited phone `MALIIT_SERVER_ADDRESS` so projected input cannot cross-talk with the phone UI.

## 2. Generation & Reset Anti-Crosstalk

- Every input-editor focus switch increments `generation` and issues an asynchronous `reset` to Maliit (`pending_resets++`).
- While `pending_resets > 0` or `!focus_active`, incoming `commitString`, `updatePreedit`, `keyEvent`, and `setSelection` callbacks from Maliit are dropped before reaching Java, preventing stale keystrokes from landing in a newly focused editor or task.
- Java (`SdInputMethods`) additionally rejects any event whose `generation` does not match the currently focused `Client`.

## 3. Bounded Payloads & Privacy Isolation

- **Text Length Caps** (`maliit-bounds.h`):
  - `SD_IME_MAX_TEXT_BYTES = 16384` (incoming commit/preedit/key text)
  - `SD_IME_MAX_SURROUNDING_BYTES = 16384` (outgoing `surroundingText`)
  - `SD_IME_MAX_LANG_BYTES = 64` (incoming `setLanguage`)
  - Truncation always respects UTF-8 codepoint boundaries (`sd_ime_utf8_bound_len`), never emitting malformed UTF-8.
- **No Unfocused or Password Leakage**:
  - When `focus == FALSE`, `hidden == TRUE` (password fields), or `activationLostEvent` arrives, `sdmaliit.c` immediately wipes cached `surrounding`, zeroes `cursor`/`anchor`, and sends empty `surroundingText`.
  - Maliit `selection()` queries return `(FALSE, "")` whenever `!focus_active || pending_resets > 0 || hidden_active`.
