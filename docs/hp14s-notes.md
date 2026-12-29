# HP 14s-dq5xxx Notes (v1.2.2)

Target: HP Laptop 14s-dq5xxx (Board 8A1F, XHCI 8086:51ed, Quanta HP TrueVision HD Camera 0408:536c on HS03), macOS Sonoma 14.8.9 (23J631).

## Changes in 1.2.2 (APFS PageGuard 1.2.2-apfs1)

CMIOBaseUnits and dyld_shared_cache_x86_64h (AVFCapture) are both UF_COMPRESSED (0x80020) on Sonoma 14.8.9. Earlier HPCamFix 1.2.1 hooked _cs_validate_page and _cs_validate_range without checking !tainted or guarding resident modified pages against APFS compressed-chunk neighbour eviction (same mechanism as the 2026-12-24 WindowServer SIGBUS crash in XeDRMFix and acidanthera/bugtracker#2575 on bluetoothd).

1.2.2 embeds PageGuard (src/PageGuard.hpp):
- Checks !tainted before patching.
- Tracks patched pages (including patterns straddling a 4 KiB page boundary in CMIOBaseUnits).
- Pre-evicts tracked neighbour pages in _vnode_pagein (64 KiB window, per-thread re-entrancy tracking).
- Restores original bytes before _cs_validate_page / _cs_validate_range revalidation.
- Boot-args: -hpcamnoevict, -hpcamnorevalidate (plus -hpcamfixoff, -hpcamfixdbg, -hpcamfixbeta, -hpcamfixnoeffects).

## Internal EFI test output (2026-12-24 13:26)

```text
HPCamFixVersion = "1.2.2"
HPCamFixPageGuardVersion = "1.2.2-apfs1"
HPCamFixPageGuardActive = Yes
HPCamFixPageGuardEviction = Yes
HPCamFixPageGuardRevalidation = Yes
HPCamFixPatchedPages = 1
HPCamFixEvictions = 0
HPCamFixEvictionErrors = 0
HPCamFixRevalidationFailures = 0
Camera: HP TrueVision HD Camera (0408:536c) enumerated cleanly
```

Binary SHA-256 (v1.2.2): b9461c7af189b72a0615787f899bbea2f926bd4f0933568f77fe0d61ec354cb1
Info.plist SHA-256: 597dbc7cb352cb14fca043c0c5cb6a07af1803bff25fc2ff3ae12ed2552ef580

## Notes

- Native Photo Booth / FaceTime Portrait, Studio Light, and Reactions stay inactive on Intel Sonoma because AppleDepth ships ANE-only CVM-H13/14/15 .hwx binaries (no CPU/GPU weights). That is not an HPCamFix bug.
- Pair with Lilu 1.7.3 (16384 B trampoline) when loading alongside AppleALC, WhateverXe, XeDRMFix, and BlueToolFixup.
