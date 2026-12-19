#!/usr/bin/env python3
"""
Patch AppleIntelTGLGraphicsMTLDriver MPSIntelPlugin_initCNNConvolution_FC (0x3da1b).

Replaces the prologue with:
    movq $0, 0x40(%rsi)   ; kernelInfo.pso = NULL
    movl $1, %eax         ; return failure so MPS falls back cleanly to standard kernels
    retq

Eliminates the 38 AIR validation failures caused by air.media.block.read.ushort8/uint8
in intel_fully_connected_weights_tex_media_block_read_tex on macOS Sonoma 14.8.9,
while leaving all other Intel-accelerated MPS CNN convolution kernels untouched.

Does NOT re-sign the output binary; sign with --info-plist-file and --code-resources-file
using your own trusted CA/key to preserve the bundle seal.
"""
import hashlib
import sys

EXPECTED_ORIG_SHA256 = "034d0fba7a6f585edd6be0e280fb2bdd54d3e7a156d4585b17a0753fa2a10da1"
PATCH_OFF = 0x3DA1B
EXPECTED_HEAD = bytes.fromhex("554889e541574156415541545348")
PATCH_BYTES = bytes.fromhex("48c7464000000000b801000000c3")


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <orig_MTLDriver> <out_MTLDriver>", file=sys.stderr)
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    data = bytearray(open(src, "rb").read())
    sha = hashlib.sha256(data).hexdigest()
    if sha != EXPECTED_ORIG_SHA256:
        raise SystemExit(f"unexpected input sha256: {sha} (expected {EXPECTED_ORIG_SHA256})")
    if bytes(data[PATCH_OFF : PATCH_OFF + len(EXPECTED_HEAD)]) != EXPECTED_HEAD:
        raise SystemExit(f"unexpected bytes at {hex(PATCH_OFF)}")

    data[PATCH_OFF : PATCH_OFF + len(PATCH_BYTES)] = PATCH_BYTES
    open(dst, "wb").write(data)
    print(f"patched {len(PATCH_BYTES)} bytes at {hex(PATCH_OFF)} -> {dst}")
    print(f"unsigned sha256: {hashlib.sha256(data).hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
