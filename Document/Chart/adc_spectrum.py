# /// script
# dependencies = ["numpy", "matplotlib"]
# ///
"""Averaged amplitude spectrum of ADC snapshots captured by adc_capture.py.

Usage: uv run adc_spectrum.py <out.pdf> <label> <capture.csv> [<label> <capture.csv> ...]
"""
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

FS = 84e6 / 4 / 40          # PCLK2 / 4 = 21 MHz ADC clock, 28 + 12 cycles
VREF, FULL = 3.3, 4096


def spectrum(path):
    data = np.loadtxt(path, delimiter=",") * VREF / FULL      # volts
    n = data.shape[1]
    win = np.hanning(n)
    spectra = [np.abs(np.fft.rfft((row - row.mean()) * win)) * 2 / win.sum()
               for row in data]
    amp = np.mean(spectra, axis=0) * 1e3                       # mV
    f = np.fft.rfftfreq(n, 1 / FS) / 1e3                       # kHz
    print(f"{path}: mean {data.mean():.3f} V, {data.shape[0]} snapshots x {n} "
          f"samples, resolution {FS / n / 1e3:.2f} kHz")
    return f, amp


def main():
    out, pairs = sys.argv[1], sys.argv[2:]
    fig, ax = plt.subplots(figsize=(6.4, 3.0))
    for label, path in zip(pairs[::2], pairs[1::2]):
        f, amp = spectrum(path)
        ax.plot(f, amp, lw=1.2, marker=".", ms=3, label=label)
    ax.set_xlim(0, FS / 2e3)
    ax.set_ylim(bottom=0)
    ax.set_xticks(range(0, int(FS / 2e3) + 1, 20))
    ax.set_xlabel("Frequency (kHz)")
    ax.set_ylabel("Amplitude at the ADC (mV)")
    ax.grid(alpha=0.3)
    ax.legend(title="Duty cycle")
    fig.tight_layout()
    fig.savefig(out)


if __name__ == "__main__":
    main()
