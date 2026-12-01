# ART VDEX no-handler index

This optional fast path uses a root-provisioned index for a verified standard VDEX. `provision.py index` checks the embedded DEX declarations and records exact method ID and code-item offset for methods whose `tries_size` is zero. An optional offset list keeps the profile sparse. `publish` verifies the backing SHA-256 and every proposed entry again before creating the binding. Perform publication outside the timed launch. The index format and the sparse selection are independent of the app's Java code.

The root provisioner holds a fresh, read-only backing file under `/home/.saildroid-vdex-tries` and publishes its attestation under `/run/saildroid-vdex-tries`. The cache path supplied to ART must open that exact backing inode. The publisher's full content check and the root-only backing directory establish trust. The runtime checks the fd identity and timestamps, and the binding CRC detects accidental payload corruption. OAT destruction removes the mapping association before release. Unbound, modified, ambiguous or unsupported inputs use the stock resolver.

Build the pinned ART sources with `art.patch`. Copy `index.h` to `art/runtime/saildroid_vdex_tries_index.h` and compile `index.cc` into libart. The hook preserves the VDEX and OAT object layout and skips only the existing eager scan of a verified zero-tries method. `toggle` changes the flag without reading the VDEX. Use a fresh process after a toggle.

The fixtures exercise an attested two-DEX AOT cache, ordered type resolution including a missing catch type, exception identity, finally, and native and abstract no-code methods. Audit mode verifies each shortcut against ART's own accessor. The corruption, replacement, changed timestamp and missing-cache cases use the original path.
