# HPCamFix

Lilu plugin + companion Metal/compiler patch scripts for the **HP TrueVision HD Camera** (`0408:536c`, XHCI `HS03` on Intel Tiger Lake `8086:51ed`) on **HP 14s-dq5xxx** running macOS Sonoma `14.8.9`.

## What HPCamFix.kext (1.2.2) does

1. **Permanently restores internal camera port `HS03`:**
   - Uses `kextList[0].sys = {true, false}` so Lilu hooks `AppleUSBXHCIPCI` even when already loaded in `BootKernelExtensions.kc`.
   - Hooks both `AppleUSBXHCIPCI::createPortPropertyTable(IOACPIPlatformDevice*, uint32_t)` and `AppleUSBXHCIPCI::getPortPropertyTable(uint32_t)`.
   - Handles the `USBMap.kext` (`AppleUSBHostMergeProperties`) boot race using an `8086:51ed` / `HS03` fallback.
   - Matches Apple's exact `UsbConnectable` type (`OSNumber(1, 8)`, handling both `OSNumber(0)` and `OSBoolean(false)`), and records diagnostic properties `HPCamFixCPPT` / `HPCamFixGPPT` on `AppleUSBXHCIPCI`.
   - Live-verified on Sonoma `14.8.9`: `"HPCamFixCPPT" = "restored-mapped"`, camera `0x143000000408536c` enumerates reliably across reboots even when `HS01=0, HS02=0`.
2. **Unlocks AVFCapture / CMIOBaseUnits camera effect format gates:**
   - Targeted `_cs_validate_page` / `_cs_validate_range` overrides scoped strictly to `CMIOBaseUnits` and the 3 `AVFCapture` format gate functions in `dyld_shared_cache_x86_64h` (does not alter global MobileGestalt / ANE checks).
   - Live-verified format flags: `formats=11 blur=11 studio=11 react=11 center=0`.

### Boot Arguments
- -hpcamfixoff — disable HPCamFix.
- -hpcamfixdbg — enable Lilu debug logging.
- -hpcamfixnoeffects — keep HS03 port fix enabled while skipping CMIOBaseUnits / AVFCapture format-gate overrides.
- -hpcamnoevict — disable APFS PageGuard neighbour pre-eviction on _vnode_pagein.
- -hpcamnorevalidate — disable APFS PageGuard original-byte revalidation on _cs_validate_page / _cs_validate_range.

1.2.2 adds APFS compressed-page PageGuard (src/PageGuard.hpp, active on Sonoma and newer) to prevent decmpfs error 94 / SIGBUS crashes on UF_COMPRESSED CMIOBaseUnits and dyld_shared_cache_x86_64h. Detailed live verification notes: [docs/hp14s-notes.md](docs/hp14s-notes.md).

## Companion Metal / GPU Bundle Patches

These scripts reproduce the binary patches applied to `/Library/GPUBundles/` (no private signing keys are included — sign outputs with your own trusted certificate):

1. [`scripts/patch_xe_adapter.py`](scripts/patch_xe_adapter.py) — patches `_xe_serialized_state` (`0x1176..0x11ba`, 61 bytes) in `XeCompilerAdapter.bundle/Contents/MacOS/adapter.dylib`:
   - Allows `ForceVISAPreRAScheduler` (`0x98`), `ForceSimdWidth` (`0x9a`, mask `0xFFC7FFFE`), and `maxTotalThreadsPerThreadgroup` (`0x9c..0x9f <= 1024`) while continuing to reject `0xd5` (`supportIndirectCommandBuffers`), `0xd6`, and other non-zero bytes.
   - Live-verified Vision/Espresso result: **`1,903 -> 0` failures** across `PersonSeg q=0/1/2`, `HandPose`, and `FaceRect`. `PTEffectPersonSegmentationVision` produces a live `512×384 R8Unorm` matte on Intel Iris Xe.
2. [`scripts/patch_mtl_fc.py`](scripts/patch_mtl_fc.py) — patches `MPSIntelPlugin_initCNNConvolution_FC` (`0x3da1b`, 14 bytes) in `AppleIntelTGLGraphicsMTLDriver.bundle/Contents/MacOS/AppleIntelTGLGraphicsMTLDriver`:
   - Sets `kernelInfo.pso = NULL` and returns `1` so MPS falls back cleanly to standard kernels instead of failing on unsupported `air.media.block.read.ushort8/uint8`.
   - Live-verified `PTEffect` compiler result: **`38 -> 0` failures** (`0/859`, `0/859`, `0/857` Metal source fails; `0` pipeline fails; `0` `Compiler failed to build request` logs).

## Known macOS Sonoma Intel Limitation (Honest Status)

Even with `0` Metal / Vision compilation failures, Apple's native **Photo Booth / FaceTime** effects (`Portrait`, `Studio Light`, and `Reactions` via `PTEffect`) remain inactive on Intel macOS Sonoma `14.8.9`:
- `AppleDepth.framework/Versions/A/Resources/MLModels/CVM-H{13,14,15}/` ships **only** `model.espresso.hwx` (precompiled Apple Silicon ANE binaries for M1/M2/M3) and an encrypted `model.espresso.net` — there are **no CPU/GPU `model.espresso.weights`**.
- With `_ANEDeviceInfo.hasANE == 0`, `ADMonocularV2Pipeline` returns `nil` -> `ANE not found` -> `Assertion failed _cvmNetwork` -> `PTEffectRendererSDOF is nil` -> `PTEffect._delegate = nil`, disabling all three native effects (even though hand gesture detection enqueues `ReactionHeart`, `ReactionThumbsUp`, `ReactionLasers`, and `ReactionBalloons`).
- Separately, `PTVFXRenderEffect` requests `MTLPixelFormatDepth32Float_Stencil8` with `MTLStorageModeManaged`, which Intel Metal rejects (requires `MTLStorageModePrivate`). Swizzling those 8 `16×16` textures to `MTLStorageModePrivate` allowed all 8 `VFX.VFXScene` templates to load in isolated tests.
- Building a custom Vision-based virtual camera (`PTEffectPersonSegmentationVision` + Metal blur) is feasible as a separate future project without patching the sealed System Volume.

## Build

```bash
export LILU_REPO=/path/to/Lilu
export MACKERNELSDK=/path/to/MacKernelSDK
./scripts/build.sh
```
