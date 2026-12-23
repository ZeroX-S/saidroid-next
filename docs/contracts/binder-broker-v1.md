# Cross-Process Contract: Private Binder Broker (`saildroid-binder-broker`)

- **Contract-ID**: `binder-broker-v1`
- **Version**: `1`
- **Status**: `active`
- **Owners**: `native/binder/saildroid-binder-broker.c`, `scripts/packaging/saildroid-binder-setup.py`
- **Tests**: `native/binder/tests/test-binder-broker.py`, `scripts/packaging/test-binder-setup.py`

## 1. Purpose & Device Binding

`saildroid-binder-broker` owns the private SailDroid Binder context manager node (`BINDER_SET_CONTEXT_MGR`) on `/home/art/runtime/binder/binder` (kernel LP64 Binder protocol v8, mmap size `128 KiB`), serving `android.os.IServiceManager` and `android.gui.SensorServer` without requiring root privileges at runtime.

## 2. Kernel ABI & Node Reservation Invariants

- Compile-time `_Static_assert` guards enforce LP64 Binder v8 layout:
  - `sizeof(struct binder_handle_cookie) == 12`
  - `sizeof(struct flat_binder_object) == 24`
  - `sizeof(struct binder_fd_object) == 24`
  - `BC_REQUEST_DEATH_NOTIFICATION == 0x400c630eU`
- Reserved node IDs:
  - `NODE_CONTEXT_MGR = 0` (`android.os.IServiceManager`)
  - `NODE_SENSOR_SERVER = 1` (`android.gui.SensorServer`)
  - `NODE_SENSOR_CONN_BASE = 0x10000` (`android.gui.SensorEventConnection`)
  - `DEATH_COOKIE_BASE = 0x20000`

## 3. Transaction Codes & Payload Limits

- ServiceManager transactions: `PING_TRANSACTION (0x5f504e47)`, `INTERFACE_TRANSACTION (0x5f4e5446)`, `GET_SERVICE (1)`, `CHECK_SERVICE (2)`, `ADD_SERVICE (3)`, `LIST_SERVICES (4)`, `LIST_BY_PREFIX (0x5f534450)`.
- Hard bounds:
  - `MAX_SERVICE_NAME_LEN = 512`
  - `MAX_STRING8_LEN = 65536`
  - `MAX_REPLY_DATA_BYTES = 64 KiB`, `MAX_REPLY_OFFSETS = 2048`
  - `SENSOR_MAX_CONNS_PER_PID = 32`
  - Control socket: `MAX_CTRL_CLIENTS = 16`, `MAX_CTRL_CMD_LEN = 256`

## 4. Security, Death & `oneway` Semantics

1. **Same-UID Access**: Only peers matching the broker's ordinary user UID (`g_my_uid`) may register services or issue control commands (`SO_PEERCRED` verified on the Unix control socket).
2. **Death Reaping**: Every registered service handle installs `BC_REQUEST_DEATH_NOTIFICATION` with a unique `DEATH_COOKIE_BASE`-derived cookie; on `BR_DEAD_BINDER`, stale entries are atomically purged so dead services are never returned by `getService`/`checkService`.
3. **Anti-Spoofing & Bounded Parcels**: Strict parcel bounds checks reject truncated/out-of-range UTF-16 strings and invalid `offsets` counts with `EX_SECURITY`/`STATUS_ERROR` without heap overrun.
4. **Oneway vs Synchronous**: Synchronous transactions always emit `BC_REPLY` (even on error) to prevent caller thread deadlocks; `TF_ONE_WAY` notifications never emit `BC_REPLY`.
