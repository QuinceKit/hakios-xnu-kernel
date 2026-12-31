#!/usr/bin/env python3
"""The host's end of the memory shared with the device, as far as `hostgpu` of the QEMU shell (tools/qemu-init/iokit.c)
needs it: it empties each slot the kernel gives out (drivers/iokit/host_slots.h).

  host_slots.py FILE      the FILE of qemu-kernel.sh --host-gpu, before the device starts; until it is stopped
"""
import mmap
import os
import struct
import sys
import time

PAGE, SLOTS, GIVEN = 0x4000, 9, 272             # (struct host_page: the words of the slots begin at GIVEN)
SCREEN = 32 << 20


def main():
    if len(sys.argv) != 2 or sys.argv[1].startswith('-'):
        sys.exit(__doc__)
    with open(sys.argv[1], 'r+b') as file:
        size = os.fstat(file.fileno()).st_size
        window = mmap.mmap(file.fileno(), size)
        slot = ((size - (SCREEN if size >= 8 * SCREEN else 0)) - PAGE) // SLOTS & ~(PAGE - 1)
        struct.pack_into('<I', window, 4, slot)
        print(f'host_slots.py: {SLOTS} slots of {slot} bytes', flush=True)
        while True:
            for i in range(SLOTS):
                owner, opened, screen, taken = struct.unpack_from('<4I', window, GIVEN + 16 * i)
                if opened != taken:
                    window.madvise(mmap.MADV_REMOVE, PAGE + i * slot, slot)
                    struct.pack_into('<I', window, GIVEN + 16 * i + 12, opened)
                    print(f'host_slots.py: slot {i} is process {owner}\'s{", the window server" if screen else ""}', flush=True)
            time.sleep(0.001)


if __name__ == '__main__':
    try:
        main()
    except KeyboardInterrupt:
        pass
