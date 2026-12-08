#!/usr/bin/env python3
"""Capture snapshots of the ADC DMA buffer through a running OpenOCD server.

Each snapshot freezes DMA2 Stream0 so the 200-sample circular buffer stops
changing, reads it together with NDTR (to restore the time order), then
restarts the DMA stream and the ADC. The CPU is never halted.

Usage: start `openocd -f Software/openocd/daplink.cfg` first, then
    python3 adc_capture.py <output.npy|.csv> [snapshots]
"""
import socket
import sys
import time

BUF_ADDR = 0x20001A8C      # current_adcBuffer (check with arm-none-eabi-nm)
N = 200

DMA2_LIFCR = 0x40026408
DMA2_S0CR = 0x40026410
DMA2_S0NDTR = 0x40026414
ADC1_SR = 0x40012000
ADC1_CR2 = 0x40012008


class OpenOcd:
    def __init__(self, host="127.0.0.1", port=6666):
        self.s = socket.create_connection((host, port), timeout=5)

    def cmd(self, c):
        self.s.sendall(c.encode() + b"\x1a")
        out = b""
        while not out.endswith(b"\x1a"):
            out += self.s.recv(65536)
        return out[:-1].decode().strip()

    def read(self, addr, width, count):
        r = self.cmd(f"read_memory {addr:#x} {width} {count}")
        return [int(v, 16) for v in r.split()]

    def write(self, addr, width, value):
        self.cmd(f"write_memory {addr:#x} {width} {{{value:#x}}}")


def snapshot(o):
    cr = o.read(DMA2_S0CR, 32, 1)[0]
    o.write(DMA2_S0CR, 32, cr & ~1)                  # stop the stream
    while o.read(DMA2_S0CR, 32, 1)[0] & 1:
        pass
    ndtr = o.read(DMA2_S0NDTR, 32, 1)[0]
    raw = o.read(BUF_ADDR, 16, N)

    # restart: ADC DMA off, clear overrun, clear stream flags, rearm, start
    cr2 = o.read(ADC1_CR2, 32, 1)[0]
    o.write(ADC1_CR2, 32, cr2 & ~(1 << 8))
    o.write(ADC1_SR, 32, 0)
    o.write(DMA2_LIFCR, 32, 0x3D)
    o.write(DMA2_S0NDTR, 32, N)
    o.write(DMA2_S0CR, 32, cr | 1)
    o.write(ADC1_CR2, 32, cr2 | (1 << 8) | (1 << 30))

    start = (N - ndtr) % N                          # oldest sample
    return raw[start:] + raw[:start]


def main():
    out = sys.argv[1]
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    o = OpenOcd()
    rows = []
    for _ in range(count):
        rows.append(snapshot(o))
        time.sleep(0.05)
    with open(out, "w") as f:
        for r in rows:
            f.write(",".join(map(str, r)) + "\n")
    print(f"{count} snapshots -> {out}; mean {sum(map(sum, rows)) / (count * N):.1f} counts")


if __name__ == "__main__":
    main()
