# HPCamFix

Lilu plugin plus Metal/compiler patch scripts for the HP TrueVision HD Camera (0408:536c, XHCI HS03 on Intel 8086:51ed) on HP 14s-dq5xxx running macOS Sonoma 14.8.9 (23J631).

## What HPCamFix.kext (1.2.2) does

1. Restores internal camera port HS03
   - Sets kextList[0].sys = {true, false} so Lilu hooks AppleUSBXHCIPCI even when already loaded in BootKernelExtensions.kc.
   - Hooks AppleUSBXHCIPCI::createPortPropertyTable(IOACPIPlatformDevice*, uint32_t) and AppleUSBXHCIPCI::getPortPropertyTable(uint32_t).
   - Handles the USBMap.kext (AppleUSBHostMergeProperties) boot race with an 8086:51ed / HS03 fallback.
   - Uses Apple's UsbConnectable type (OSNumber(1, 8), handling both OSNumber(0) and OSBoolean(false)) and publishes HPCamFixCPPT / HPCamFixGPPT on AppleUSBXHCIPCI.
   - Checked on Sonoma 14.8.9: HPCamFixCPPT = restored-mapped, camera 0x143000000408536c shows up across reboots even when HS01=0, HS02=0.
2. Unlocks AVFCapture / CMIOBaseUnits camera effect format gates
   - Scoped _cs_validate_page / _cs_validate_range patches for CMIOBaseUnits and the 3 AVFCapture format-gate functions in dyld_shared_cache_x86_64h (does not change global MobileGestalt or ANE checks).
   - Format flags seen on Sonoma 14.8.9: formats=11 blur=11 studio=11 react=11 center=0.
3. APFS PageGuard (1.2.2-apfs1, src/PageGuard.hpp)
   - Active on Sonoma and newer (off in safe mode -x).
   - Prevents decmpfs error 94 / SIGBUS crashes on UF_COMPRESSED CMIOBaseUnits and dyld_shared_cache_x86_64h by checking !tainted, tracking patched pages, pre-evicting neighbour pages on _vnode_pagein, and restoring original bytes during revalidation.
   - See [docs/hp14s-notes.md](docs/hp14s-notes.md) for hashes and test output.

## Boot-args

- -hpcamfixoff: disable HPCamFix
- -hpcamfixdbg: enable Lilu debug logging
- -hpcamfixbeta: allow loading on unsupported/beta macOS kernels
- -hpcamfixnoeffects: keep HS03 fix enabled while skipping CMIOBaseUnits / AVFCapture patches
- -hpcamnoevict: disable PageGuard neighbour pre-eviction on _vnode_pagein
- -hpcamnorevalidate: disable PageGuard original-byte restore on _cs_validate_page / _cs_validate_range

## IORegistry keys

On AppleUSBXHCIPCI:
- HPCamFixCPPT, HPCamFixGPPT (nonnull-mapped, nonnull-fallback, restored-mapped, restored-fallback, or alloc-fail)

On root (/):
- HPCamFixVersion, HPCamFixPageGuardVersion, HPCamFixPageGuardActive, HPCamFixPageGuardEviction, HPCamFixPageGuardRevalidation
- HPCamFixPatchedPages, HPCamFixEvictions, HPCamFixEvictionErrors, HPCamFixRevalidations, HPCamFixRevalidationFailures

## Companion Metal / GPU bundle patches

These scripts reproduce the binary patches under /Library/GPUBundles/ (no private signing keys are included; sign outputs with your own trusted certificate):

1. [scripts/patch_xe_adapter.py](scripts/patch_xe_adapter.py): patches _xe_serialized_state (0x1176..0x11ba, 61 bytes) in XeCompilerAdapter.bundle/Contents/MacOS/adapter.dylib.
   - Allows ForceVISAPreRAScheduler (0x98), ForceSimdWidth (0x9a, mask 0xFFC7FFFE), and maxTotalThreadsPerThreadgroup (0x9c..0x9f <= 1024), while still rejecting 0xd5 (supportIndirectCommandBuffers), 0xd6, and other non-zero bytes.
   - Vision/Espresso result: 1,903 -> 0 failures across PersonSeg q=0/1/2, HandPose, and FaceRect. PTEffectPersonSegmentationVision produces a 512x384 R8Unorm matte on Intel Iris Xe.
2. [scripts/patch_mtl_fc.py](scripts/patch_mtl_fc.py): patches MPSIntelPlugin_initCNNConvolution_FC (0x3da1b, 14 bytes) in AppleIntelTGLGraphicsMTLDriver.bundle/Contents/MacOS/AppleIntelTGLGraphicsMTLDriver.
   - Sets kernelInfo.pso = NULL and returns 1 so MPS falls back to standard kernels instead of failing on unsupported air.media.block.read.ushort8/uint8.
   - PTEffect compiler result: 38 -> 0 failures (0/859, 0/859, 0/857 Metal source fails, 0 pipeline fails, 0 Compiler failed to build request logs).

## Intel Sonoma limitation

Even with 0 Metal / Vision compile failures, Apple's native Photo Booth and FaceTime effects (Portrait, Studio Light, Reactions via PTEffect) stay inactive on Intel Sonoma 14.8.9:
- AppleDepth.framework/Versions/A/Resources/MLModels/CVM-H{13,14,15}/ ships only model.espresso.hwx (Apple Silicon ANE binaries) and encrypted model.espresso.net, with no CPU/GPU model.espresso.weights.
- With _ANEDeviceInfo.hasANE == 0, ADMonocularV2Pipeline returns nil -> ANE not found -> Assertion failed _cvmNetwork -> PTEffectRendererSDOF is nil -> PTEffect._delegate = nil, disabling all three native effects even though hand gesture detection still queues ReactionHeart, ReactionThumbsUp, ReactionLasers, and ReactionBalloons.
- Separately, PTVFXRenderEffect asks for MTLPixelFormatDepth32Float_Stencil8 with MTLStorageModeManaged, which Intel Metal rejects (requires MTLStorageModePrivate). Swizzling those 8 16x16 textures to MTLStorageModePrivate let all 8 VFX.VFXScene templates load in isolated tests.
- A separate Vision-based virtual camera (PTEffectPersonSegmentationVision + Metal blur) would avoid touching the sealed System Volume.

## Build

```sh
export LILU_REPO=/path/to/Lilu
export MACKERNELSDK=/path/to/MacKernelSDK
./scripts/build.sh
```
