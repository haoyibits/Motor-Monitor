# /// script
# dependencies = ["numpy", "matplotlib"]
# ///
"""Plot a speed-loop trace recorded by pid_capture.py.

Usage: uv run pid_plot.py <capture.csv> <out.pdf> [restart_delay_s]
Empty rows (samples lost in a capture) are left as gaps. The trace is not
recorded while the motor is stopped, so after an overcurrent trip (detected as
the setpoint ramp starting again from zero) the samples are shifted by the
auto-restart delay and the stopped interval is shaded.
"""
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np


def main():
    src, out = sys.argv[1], sys.argv[2]
    delay = float(sys.argv[3]) if len(sys.argv) > 3 else 3.0
    t, sp, meas, duty = np.genfromtxt(src, delimiter=",", skip_header=1,
                                      unpack=True, missing_values="",
                                      filling_values=np.nan)
    trips = [i for i in range(1, len(t)) if sp[i] < sp[i - 1] - 20]
    stops = []
    for i in trips:
        stops.append((t[i] - 0.05, t[i] - 0.05 + delay))
        t[i:] += delay
        t = np.insert(t, i, np.nan)              # break the line across the stop
        sp, meas, duty = (np.insert(a, i, np.nan) for a in (sp, meas, duty))
    fig, (ax1, ax2) = plt.subplots(2, 1, sharex=True, figsize=(6.4, 4.2),
                                   gridspec_kw={"height_ratios": [2, 1]})
    ax1.plot(t, sp, lw=1.2, color="0.4", ls="--", label="Setpoint")
    ax1.plot(t, meas, lw=1.2, color="C0", label="Measured")
    ax1.set_ylabel("Speed (rpm)")
    ax1.set_ylim(0, 120)
    ax1.legend(loc="lower right")
    ax2.plot(t, duty, lw=1.2, color="C1")
    ax2.set_ylabel("Duty (%)")
    ax2.set_ylim(0, 100)
    ax2.set_xlabel("Time (s)")
    ax2.set_xlim(0, np.nanmax(t))
    for ax in (ax1, ax2):
        ax.grid(alpha=0.3)
        for a, b in stops:
            ax.axvspan(a, b, color="C3", alpha=0.12, lw=0)
    for a, b in stops:
        ax1.annotate("Overcurrent trip,\nrestart after %.0f s" % delay,
                     ((a + b) / 2, 30), xytext=(a - 1.0, 30), fontsize=8,
                     color="C3", va="center", ha="right",
                     arrowprops=dict(arrowstyle="-", color="C3", lw=0.6))
    fig.tight_layout()
    fig.savefig(out)


if __name__ == "__main__":
    main()
