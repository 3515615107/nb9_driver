#!/usr/bin/env python3
# Minimal NB9 probe: ioctl(0, OP_CMD_HOOK_STATUS=618, &status)
# Run as root on the phone (Termux: su -c 'python3 test_probe.py')
import fcntl
import struct
import sys

OP_CMD_HOOK_STATUS = 618
buf = bytearray(72)
try:
    fcntl.ioctl(0, OP_CMD_HOOK_STATUS, buf, True)
except OSError as e:
    print("ioctl failed:", e)
    sys.exit(1)

(active, armed, pad, pid, vaddr, target, r0, r1, r2, s0, s1, s2,
 scount, soff, hits, x0) = struct.unpack_from("<BBHiQQ8IQQ", buf, 0)

print("active=%d armed=%d pid=%d vaddr=0x%x target=0x%x" %
      (active, armed, pid, vaddr, target))
print("rot=%08x %08x %08x stack_rot=%08x %08x %08x count=%d off=%d" %
      (r0, r1, r2, s0, s1, s2, scount, soff))
print("hits=%d captured_x0=0x%x" % (hits, x0))
