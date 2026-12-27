# Cross-Process Contract: `HostManager1` Session D-Bus Control Plane

- **Contract-ID**: `host-manager-dbus-v1`
- **Version**: `1`
- **Status**: `active`
- **Owners**: `native/host/host-manager.cpp`, `native/host/host-api.cpp`, `native/host/host-entry.cpp`
- **Tests**: `native/host/tests/run-vm.sh`, `scripts/device/tests/check-full-stack-audit-regressions.py`

## 1. Bus Coordinates

- Bus: User Session D-Bus (`$DBUS_SESSION_BUS_ADDRESS`)
- Well-known Name: `org.saildroid.HostManager`
- Object Path: `/org/saildroid/HostManager`
- Interface: `org.saildroid.HostManager1`

## 2. Core Method & Signal Surface

- **Lifecycle & Registration**: `RegisterHost(ss)->(bs)`, `GetState(s)->(s)`, `SetState(ss)`, `WindowEvent(ssi)`, `WatchWaylandFd(sh)`, `SetProcessFlag(ssb)`, `TryAcquireHeavy(s)->(b)`, `ReleaseHeavy(s)`, `EnsureBroker()`, `Activate(ss)`, `ActivateApplication(ss)`, `Close(ss)`, `ForceStopPackage(s)->(i)`, `Freeze(s)`, `Thaw(s)`, `ReclaimMemory(i)->(i)`.
- **Subprocess Spawning**: `StartService(sss)`, `StartActivityProcess(sss)`, `StartProviderProcess(sss)`, `StartReceiverProcess(sss)`.
- **Host Integration**: `OpenApplication(s)`, `OpenExternalUrl(s)`, `OpenHostSettings(s)`, `OpenInstaller(s)`, `NotifyPackageChanged(ssb)`, `NotifyMediaFile(s)->(b)`, `ShareToHost(...)`, `PostNotification(...)`, `CancelNotification(ss)`, `CancelAllNotifications(s)`, `NotificationsAvailable()->(b)`.
- **Cross-App Intents**: `StartCrossAppIntent(...)`, `FetchCrossAppPayload(s)->(s)`, `DeliverCrossAppResult(...)`.
- **Session Clipboard & Media Fallback**: `ClipboardPut(tsss)`, `ClipboardGet()->(tss)`, `ClipboardPutMedia(tssh)`, `ClipboardGetMedia()->(tsh)`.
- **Media & Capabilities**: `UpdateMediaSession(...)` (MPRIS2 owner-instance tracking), `KernelCaps()->(s)`.
- **Multi-API Policy & Runtime Slots**: `GetApiPolicy()->(s)`, `SetGlobalApiPolicy(si)->(bs)`, `SetAppApiOverride(ss)->(bs)`, `ControlRuntimeSlot(ss)->(bs)` (manager/CLI privileged; enforces host kernel eligibility, mutual exclusion across active container slots, and automatic force-stop of target apps on API override switch).
- **Signals**: `StateChanged(s)`, `TimeZoneChanged(s)`.

## 3. Security & Identity Invariants

1. **Caller Identity Verification**: Privileged operations resolve the D-Bus sender's Unix PID via `GetConnectionUnixProcessID` and bind it to the registered SailDroid `instance`/`package` record (`caller_package_for_pid`). Callers cannot spoof another package's identity.
2. **Focus Gate**: `ClipboardGet`, `ClipboardGetMedia`, `OpenExternalUrl`, `OpenHostSettings`, and cross-app foreground launches require the calling package to be the active focused foreground family (`caller_focused == true`), blocking background data exfiltration or hijacking.
3. **MCE Power & Freeze Discipline**: Subscribes to `com.nokia.mce.signal` (`display_status_ind`, `tklock_mode_ind`). Frozen background families are never woken on screen transitions; they receive `host_resume:<seq>:<interactive>:<locked>` on foreground thaw.
4. **MPRIS Instance Ownership**: `mpris_state.owner_instance` records the exact instance key (e.g. phone vs `.car` projection) that published playback metadata; MPRIS `Play`/`Pause`/`Raise` commands route to `owner_instance` first.
5. **Memory & FD Hygiene**: `ClipboardPutMedia` validates MIME allowlist (`image/png`, `image/jpeg`, `image/webp`), caps payload at 16 MiB, copies into a sealed `memfd_create` (or unlinked `0600` tmpfile), and rejects non-regular/oversized FDs.
