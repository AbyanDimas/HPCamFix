#!/usr/bin/env python3
"""
Patch XeCompilerAdapter.bundle/Contents/MacOS/adapter.dylib (_xe_serialized_state @ 0x1176).

Allows AppleIntelTGLGraphicsMTLDriver compute state fields:
  - 0x98: ForceVISAPreRAScheduler in {0, 1}
  - 0x99: 0
  - 0x9a: ForceSimdWidth (mask 0xFFC7FFFE permits 0/8/16/32)
  - 0x9b: 0
  - 0x9c..0x9f: maxTotalThreadsPerThreadgroup <= 1024
while continuing to reject 0xd5 (supportIndirectCommandBuffers), 0xd6,
all other non-zero bytes in [4..214], and sentinel byte 215 != 1.

Does NOT re-sign the output binary; sign it with your own trusted CA/key.
"""
import hashlib
import struct
import sys

EXPECTED_ORIG_SHA256 = "86e952ba60f3ccabe555b6586e2445b21eaff2f76ba2a7b92054673f8cca382f"
PATCH_START = 0x1176
PATCH_LIMIT = 0x11BA
RESUME_ADDR = 0x11C3
ERR_STR_ADDR = 0x25D0
EXPECTED_HEAD = bytes.fromhex("b907000000488d054e140000")


def build_patch() -> bytes:
    patch = bytearray()

    def cur() -> int:
        return PATCH_START + len(patch)

    fails = []

    def ja_fail() -> None:
        fails.append((len(patch), cur()))
        patch.extend(b"\x77\x00")

    def jne_fail() -> None:
        fails.append((len(patch), cur()))
        patch.extend(b"\x75\x00")

    # leaq "Xe compiler unsupported compute state"(%rip), %rax
    patch += b"\x48\x8d\x05" + struct.pack("<i", ERR_STR_ADDR - (cur() + 7))
    # movl 0x98(%rdi), %edx; testl $0xFFC7FFFE, %edx; jne fail
    patch += b"\x8b\x97\x98\x00\x00\x00"
    patch += b"\xf7\xc2\xfe\xff\xc7\xff"
    jne_fail()
    # cmpl $1024, 0x9c(%rdi); ja fail
    patch += b"\x81\xbf\x9c\x00\x00\x00\x00\x04\x00\x00"
    ja_fail()
    # push $4; pop %rcx
    patch += b"\x6a\x04\x59"

    loop = cur()
    patch += b"\x80\xf9\x98"
    jb1_i, jb1_a = len(patch), cur()
    patch += b"\x72\x00"
    patch += b"\x80\xf9\xa0"
    jb2_i, jb2_a = len(patch), cur()
    patch += b"\x72\x00"

    chk = cur()
    patch += b"\x80\x3c\x0f\x00"
    jne_fail()

    nxt = cur()
    patch += b"\xff\xc1"
    patch += b"\x80\xf9\xd7"
    patch += b"\x72" + struct.pack("<b", loop - (cur() + 2))
    patch += b"\xeb" + struct.pack("<b", RESUME_ADDR - (cur() + 2))

    patch[jb1_i + 1] = chk - (jb1_a + 2)
    patch[jb2_i + 1] = nxt - (jb2_a + 2)
    for idx, addr in fails:
        disp = PATCH_LIMIT - (addr + 2)
        if not (-128 <= disp <= 127):
            raise ValueError(f"branch out of range at {hex(addr)}: {disp}")
        patch[idx + 1] = disp & 0xFF

    if cur() > PATCH_LIMIT:
        raise ValueError(f"patch too large: {len(patch)} bytes")
    patch += b"\x90" * (PATCH_LIMIT - cur())
    return bytes(patch)


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <orig_adapter.dylib> <out_adapter.dylib>", file=sys.stderr)
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    data = bytearray(open(src, "rb").read())
    sha = hashlib.sha256(data).hexdigest()
    if sha != EXPECTED_ORIG_SHA256:
        raise SystemExit(f"unexpected input sha256: {sha} (expected {EXPECTED_ORIG_SHA256})")
    if bytes(data[PATCH_START : PATCH_START + len(EXPECTED_HEAD)]) != EXPECTED_HEAD:
        raise SystemExit("unexpected prologue bytes at 0x1176")

    patch = build_patch()
    data[PATCH_START:PATCH_LIMIT] = patch
    open(dst, "wb").write(data)
    print(f"patched {len(patch)} bytes at {hex(PATCH_START)}..{hex(PATCH_LIMIT)} -> {dst}")
    print(f"unsigned sha256: {hashlib.sha256(data).hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
