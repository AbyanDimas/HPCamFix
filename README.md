# HPCamFix

Lilu plugin (1.2.2) plus two Metal/compiler patch scripts for the HP TrueVision HD Camera (0408:536c, XHCI HS03 on Intel 8086:51ed) on HP 14s-dq5xxx running macOS Sonoma 14.8.9 (23J631).

Targets KernelVersion::BigSur through KernelVersion::Sequoia (PageGuard activates on Sonoma and newer; safe mode -x disables PageGuard). See [docs/hp14s-notes.md](docs/hp14s-notes.md) for hashes and internal EFI test output.

## 1. Restoring internal camera port HS03

AppleUSBXHCIPCI can already be resident in BootKernelExtensions.kc before Lilu callbacks run, so HPCamFix configures kextList[0].sys = {true, false} and hooks both createPortPropertyTable and getPortPropertyTable:

```cpp
KernelPatcher::RouteRequest requests[] {
    {
        "__ZN15AppleUSBXHCIPCI23createPortPropertyTableEP20IOACPIPlatformDevicej",
        hookedCreatePortPropertyTable,
        origCreatePortPropertyTable
    },
    {
        "__ZN15AppleUSBXHCIPCI20getPortPropertyTableEj",
        hookedGetPortPropertyTable,
        origGetPortPropertyTable
    }
};
```

Because USBMap.kext (AppleUSBHostMergeProperties) may not have merged yet during early XHCI probe, isTargetHs03() checks the ports/HS03 dictionary first and falls back to matching PCI 8086:51ed with ACPI name HS03 on portNumber == 3:

```cpp
static bool isTargetHs03(IOService *that, IOService *acpiDevice, uint32_t portNumber,
                         uint64_t &connectorOut, bool &usedFallbackOut) {
    connectorOut = 255;
    usedFallbackOut = false;
    if (!that || portNumber != 3)
        return false;

    if (auto ports = OSDynamicCast(OSDictionary, that->getProperty("ports"))) {
        if (auto hs03 = OSDynamicCast(OSDictionary, ports->getObject("HS03"))) {
            if (auto connNum = OSDynamicCast(OSNumber, hs03->getObject("UsbConnector")))
                connectorOut = connNum->unsigned8BitValue();
            return true;
        }
    }

    const char *acpiName = (acpiDevice && acpiDevice->getName()) ? acpiDevice->getName() : "HS03";
    if (isHp14sXhci(that) && strcmp(acpiName, "HS03") == 0) {
        usedFallbackOut = true;
        return true;
    }
    return false;
}
```

When Apple's original function returns null, makeHs03PropertyTable() builds a fresh table with UsbConnectable = OSNumber(1, 8), UsbConnector = 255 (or mapped value), port, and name. When non-null, ensureHs03Connectable() handles both OSNumber(0) and OSBoolean(false) and rewrites UsbConnectable as OSNumber(1, 8) to match Apple's expected type.

Status on Sonoma 14.8.9: HPCamFixCPPT = restored-mapped, camera 0x143000000408536c shows up across reboots even when HS01=0, HS02=0.

## 2. Camera effect format-gate overrides

Instead of patching global MobileGestalt / ANE checks (which stalls Vision.framework), HPCamFix patches only the +N9mZUAHooNvMiQnjeTJ8g call site inside CMIOBaseUnits and 3 functions in AVFCapture (dyld_shared_cache_x86_64h), replacing the 5-byte call with mov al, 1; nop; nop; nop (B0 01 90 90 90):

| Target | Page offset | Bytes changed |
| :--- | :--- | :--- |
| CMIOBaseUnits (PortraitBlur) | dynamic scan | E8 51 20 0F 00 -> B0 01 90 90 90 |
| AVCaptureBackgroundBlurUnavailableReasonsForFormat | 0x066 | E8 3F 45 0E 00 -> B0 01 90 90 90 |
| AVCaptureStudioLightingUnavailableReasonsForFormat | 0x1F4 | E8 B1 43 0E 00 -> B0 01 90 90 90 |
| AVCaptureReactionEffectsUnavailableReasonsForFormat | 0x382 | E8 23 42 0E 00 -> B0 01 90 90 90 |

```cpp
// CMIOBaseUnits PortraitBlur format gate
static const uint8_t kCmioPortraitFind[] = {
    0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x9E, 0xF7, 0x12, 0x00,
    0xE8, 0x51, 0x20, 0x0F, 0x00,
    0x88, 0x05, 0xC3, 0x31, 0x13, 0x00, 0x5D, 0xC3
};
static const uint8_t kCmioPortraitRepl[] = {
    0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x9E, 0xF7, 0x12, 0x00,
    0xB0, 0x01, 0x90, 0x90, 0x90,
    0x88, 0x05, 0xC3, 0x31, 0x13, 0x00, 0x5D, 0xC3
};
```

In patchValidatedRegion(), CMIOBaseUnits matches can straddle a 4 KiB page boundary, so both firstPage and lastPage are snapshotted into gScratchPage before writing and tracked separately.

Format flags seen on Sonoma 14.8.9: formats=11 blur=11 studio=11 react=11 center=0.

## 3. APFS PageGuard (1.2.2-apfs1, src/PageGuard.hpp)

On Sonoma 14.8.9, CMIOBaseUnits and dyld_shared_cache_x86_64h are both UF_COMPRESSED (0x80020). Modifying a resident page inside a 16 KiB decmpfs chunk and letting memory pressure evict a neighbour page causes decmpfs error 94 / SIGBUS on refault (same kernel behavior as XeDRMFix and acidanthera/bugtracker#2575).

PageGuard fixes this without modifying the sealed System Volume:
- Table constants: kPageSize = 4096, kChunkSize = 0x10000 (64 KiB covers 16/32/64 KiB chunks), kMaxTrackedPages = 8, kMaxActiveThreads = 16.
- Only patches after _cs_validate_page / _cs_validate_range succeeds with *tainted == 0.
- Hooks _vnode_pagein (when vp != nullptr && upl == nullptr): calls selectNeighbours() to find tracked neighbour pages in the same 64 KiB window (excluding start + required), guards same-thread recursion per (thread, vp) using ActiveThreadSet so concurrent threads do not skip eviction, and calls _ubc_msync(..., UBC_INVALIDATE) outside gTrackedLock.
- Before calling original _cs_validate_page / _cs_validate_range, restoreTrackedRegion() puts original 4 KiB bytes back if a resident patched page is being revalidated, then patchValidatedRegion() re-applies the patch if validation passed.

```cpp
static int patchedVnodePagein(vnode_t vp, upl_t upl, upl_offset_t upl_offset,
                              vm_object_offset_t f_offset, upl_size_t size,
                              int flags, int *errorp) {
    if (vp != nullptr && upl == nullptr && __atomic_load_n(&gTrackedCount, __ATOMIC_ACQUIRE) != 0)
        evictPatchedNeighbours(vp, f_offset, size, upl_offset);
    return FunctionCast(patchedVnodePagein, origVnodePagein)(
        vp, upl, upl_offset, f_offset, size, flags, errorp);
}
```

## 4. Boot-args and IORegistry keys

Boot-args:
- -hpcamfixoff: disable HPCamFix
- -hpcamfixdbg: enable Lilu debug logging
- -hpcamfixbeta: allow loading on unsupported/beta macOS kernels
- -hpcamfixnoeffects: keep HS03 fix enabled, skip CMIOBaseUnits / AVFCapture patches
- -hpcamnoevict: disable PageGuard neighbour pre-eviction on _vnode_pagein
- -hpcamnorevalidate: disable PageGuard original-byte restore on _cs_validate_page / _cs_validate_range

IORegistry keys on AppleUSBXHCIPCI:
- HPCamFixCPPT, HPCamFixGPPT (nonnull-mapped, nonnull-fallback, restored-mapped, restored-fallback, or alloc-fail)

IORegistry keys on root (/):
- HPCamFixVersion, HPCamFixPageGuardVersion, HPCamFixPageGuardActive, HPCamFixPageGuardEviction, HPCamFixPageGuardRevalidation
- HPCamFixPatchedPages, HPCamFixEvictions, HPCamFixEvictionErrors, HPCamFixRevalidations, HPCamFixRevalidationFailures

Quick check:
```sh
ioreg -rd1 -l | grep -E 'HPCamFix(Version|PageGuard|Patched|Evict|Reval)'
ioreg -r -c AppleUSBXHCIPCI | grep -E 'HPCamFix(CPPT|GPPT)'
```

## 5. Companion Metal / GPU bundle patch scripts

Both scripts check the exact input SHA-256 and prologue bytes before patching, and do not re-sign output binaries (sign with your own trusted certificate; use --info-plist-file and --code-resources-file for MTLDriver to keep the bundle seal intact).

### scripts/patch_xe_adapter.py (adapter.dylib)
- Target: XeCompilerAdapter.bundle/Contents/MacOS/adapter.dylib (_xe_serialized_state at 0x1176..0x11ba, 61 bytes, resume at 0x11c3).
- Expected input SHA-256: 86e952ba60f3ccabe555b6586e2445b21eaff2f76ba2a7b92054673f8cca382f
- Expected prologue: b907000000488d054e140000
- Checks 0x98..0x9b against mask 0xFFC7FFFE (permits ForceVISAPreRAScheduler in {0, 1} and ForceSimdWidth in {0, 8, 16, 32}), checks 0x9c..0x9f <= 1024 (maxTotalThreadsPerThreadgroup), and still rejects 0xd5 (supportIndirectCommandBuffers), 0xd6, other non-zero bytes in [4..214], and sentinel byte 215 != 1.
- Vision/Espresso result: 1,903 -> 0 failures across PersonSeg q=0/1/2, HandPose, and FaceRect. PTEffectPersonSegmentationVision produces a 512x384 R8Unorm matte on Intel Iris Xe.

```sh
python3 scripts/patch_xe_adapter.py /path/to/orig/adapter.dylib /tmp/adapter.dylib
```

### scripts/patch_mtl_fc.py (AppleIntelTGLGraphicsMTLDriver)
- Target: AppleIntelTGLGraphicsMTLDriver.bundle/Contents/MacOS/AppleIntelTGLGraphicsMTLDriver (MPSIntelPlugin_initCNNConvolution_FC at 0x3da1b, 14 bytes).
- Expected input SHA-256: 034d0fba7a6f585edd6be0e280fb2bdd54d3e7a156d4585b17a0753fa2a10da1
- Expected prologue: 554889e541574156415541545348
- Replacement bytes: 48c7464000000000 b801000000 c3:

```asm
movq $0, 0x40(%rsi)   ; kernelInfo.pso = NULL
movl $1, %eax         ; return failure so MPS falls back to standard kernels
retq
```

- PTEffect compiler result: 38 -> 0 failures (0/859, 0/859, 0/857 Metal source fails, 0 pipeline fails, 0 Compiler failed to build request logs) caused by unsupported air.media.block.read.ushort8/uint8. Other Intel MPS CNN kernels stay untouched.

```sh
python3 scripts/patch_mtl_fc.py /path/to/orig/AppleIntelTGLGraphicsMTLDriver /tmp/AppleIntelTGLGraphicsMTLDriver
```

## 6. Intel Sonoma limitation

Even with 0 Metal / Vision compile failures, Apple's native Photo Booth and FaceTime effects (Portrait, Studio Light, Reactions via PTEffect) stay inactive on Intel Sonoma 14.8.9:
- AppleDepth.framework/Versions/A/Resources/MLModels/CVM-H{13,14,15}/ ships only model.espresso.hwx (Apple Silicon ANE binaries) and encrypted model.espresso.net, with no CPU/GPU model.espresso.weights.
- With _ANEDeviceInfo.hasANE == 0, ADMonocularV2Pipeline returns nil -> ANE not found -> Assertion failed _cvmNetwork -> PTEffectRendererSDOF is nil -> PTEffect._delegate = nil, disabling all three native effects even though hand gesture detection still queues ReactionHeart, ReactionThumbsUp, ReactionLasers, and ReactionBalloons.
- Separately, PTVFXRenderEffect asks for MTLPixelFormatDepth32Float_Stencil8 with MTLStorageModeManaged, which Intel Metal rejects (requires MTLStorageModePrivate). Swizzling those 8 16x16 textures to MTLStorageModePrivate let all 8 VFX.VFXScene templates load in isolated tests.
- Building a separate Vision-based virtual camera (PTEffectPersonSegmentationVision + Metal blur) avoids touching the sealed System Volume.

## 7. Build

Requires macOS Xcode Command Line Tools, Lilu, and MacKernelSDK. scripts/build.sh compiles with -arch x86_64 -mmacosx-version-min=11.0 -mkernel -std=c++17 -fno-rtti -fno-exceptions -Os, links with ld -kext against -lkmodc++ -lkmod, runs plutil -lint on Info.plist, checks otool -hv, verifies required symbols (_kmod_info, __realmain, __antimain, __start, __stop, _HPCamFix_kern_start, _HPCamFix_kern_stop), and prints SHA-256.

```sh
export LILU_REPO=/path/to/Lilu
export MACKERNELSDK=/path/to/MacKernelSDK
./scripts/build.sh
```

## 8. Credits and references

- [Acidanthera](https://github.com/acidanthera): Lilu kernel patcher, MacKernelSDK, and the acidanthera/bugtracker#2575 root-cause notes on APFS decmpfs error 94 / SIGBUS.
- [AbyanDimas/XeDRMFix](https://github.com/AbyanDimas/XeDRMFix): shared PageGuard.hpp implementation adapted for CMIOBaseUnits and dyld_shared_cache_x86_64h.
- [b00t0x/WhateverXe-Graphics](https://github.com/b00t0x/WhateverXe-Graphics): Tiger Lake / Alder Lake GPU bundles targeted by scripts/patch_xe_adapter.py and scripts/patch_mtl_fc.py.
- [corpnewt/USBMap](https://github.com/corpnewt/USBMap): USB port map workflow (AppleUSBHostMergeProperties) that interacts with HS03 boot order.
