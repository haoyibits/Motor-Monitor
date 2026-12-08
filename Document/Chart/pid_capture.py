#!/usr/bin/env python3
"""Record the speed-loop trace (motor_pid_trace) through a running OpenOCD.

The firmware pushes one {setpoint, measured, duty} sample into a 64-entry ring
buffer on every 100 ms control update. This script polls the ring buffer
without halting the CPU and appends the new samples to a CSV file, so a run
longer than 6.4 s is recorded without gaps.

Usage: start `openocd -f Software/openocd/daplink.cfg` first, then
    python3 pid_capture.py <output.csv> [seconds]
"""
import struct
import sys
import time

from adc_capture import OpenOcd

TRACE_ADDR = 0x20001CC4    # motor_pid_trace (check with arm-none-eabi-nm)
CAP = 64
PERIOD = 0.1               # s, speed-loop update period


def read_trace(o):
    # Read head/count before the samples: a push landing during the sample
    # read then only touches the slot at head, which is not consumed until
    # the next poll. Reading head last would count that slot while its
    # contents are still the sample from 64 updates earlier.
    head_count = o.read(TRACE_ADDR + CAP * 12, 32, 1)[0]
    head, count = head_count & 0xFFFF, head_count >> 16
    words = o.read(TRACE_ADDR, 32, CAP * 3)
    raw = struct.pack(f"<{len(words)}I", *words)
    samples = list(struct.iter_unpack("<3f", raw))
    return samples, head, count


def main():
    out = sys.argv[1]
    duration = float(sys.argv[2]) if len(sys.argv) > 2 else 20.0
    o = OpenOcd()
    _, last_head, last_count = read_trace(o)
    rows = []
    t_end = time.time() + duration
    while time.time() < t_end:
        time.sleep(0.5)
        samples, head, count = read_trace(o)
        if count < last_count:                   # trace reset (motor restarted)
            new = count
        else:
            new = (head - last_head) % CAP
        for i in range(new):
            rows.append(samples[(head - new + i) % CAP])
        if new:
            s = rows[-1]
            print(f"\r{len(rows) * PERIOD:6.1f} s  set {s[0]:6.1f}  "
                  f"meas {s[1]:6.1f} rpm  duty {s[2]:5.1f} %", end="", flush=True)
        last_head, last_count = head, count
    with open(out, "w") as f:
        f.write("t_s,setpoint_rpm,measured_rpm,duty_percent\n")
        for i, (sp, m, d) in enumerate(rows):
            f.write(f"{i * PERIOD:.1f},{sp:.3f},{m:.3f},{d:.3f}\n")
    print(f"\n{len(rows)} samples -> {out}")


if __name__ == "__main__":
    main()
