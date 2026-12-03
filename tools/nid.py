"""PS3 NID = first 4 bytes of SHA-1(name + fixed suffix)."""
import hashlib
import struct
import sys

SUFFIX = bytes([0x67, 0x59, 0x65, 0x99, 0x04, 0x25, 0x04, 0x90, 0x56, 0x64, 0x27, 0x49, 0x94, 0x89, 0x74, 0x1A])


def nid(name, le=True):
    d = hashlib.sha1(name.encode() + SUFFIX).digest()
    return struct.unpack("<I" if le else ">I", d[:4])[0]


if __name__ == "__main__":
    tests = [("sceNpDrmIsAvailable", 0xad218faf), ("sceNpDrmProcessExitSpawn2", 0xe6c8f3f9),
             ("_sys_process_atexitspawn", 0x2c847572), ("sys_game_process_exitspawn2", 0x67f9fedb)]
    for n, want in tests:
        print(n, hex(nid(n, True)), hex(nid(n, False)), hex(want))
