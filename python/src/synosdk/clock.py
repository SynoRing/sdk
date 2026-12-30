"""Device-to-host clock mapping: active calibration with a passive fallback."""

import time
from collections import deque
from dataclasses import asdict

from .types import ClockSync


class DeviceClock:
    """Drift regression with bounded slew; IMU and touch share one time axis."""

    def __init__(self):
        self.wall_delta = time.time() - time.monotonic()
        self.slope = 1.0
        self.offset = None
        self.points = deque(maxlen=30)
        self.window = None
        self.lowest = None
        self.last_dev = None
        self.last_host = None
        self.boot_id = None
        self.calibration_id = 0
        self.calibration = None
        self.syncing = False
        self.error = None
        self.active_points = deque(maxlen=30)
        self.retired_boots = set()
        self.monotonic_correction_us = 0.0

    def reset(self):
        """Reset the offset, keep the learned drift."""
        self.offset = self.window = self.lowest = self.last_dev = self.last_host = None
        self.points.clear()
        self.active_points.clear()
        self.calibration = None
        self.monotonic_correction_us = 0.0

    def set_boot(self, boot_id):
        """Reset only for a new boot; reject delayed packets from retired boots."""
        if not boot_id or boot_id == self.boot_id:
            return True
        if boot_id in self.retired_boots:
            return False
        if self.boot_id:
            self.retired_boots.add(self.boot_id)
        self.reset()
        self.slope = 1.0
        self.boot_id = boot_id
        self.error = None
        return True

    def snapshot(self, now=None):
        """JSON-compatible calibration and current quality estimate."""
        now = time.monotonic() if now is None else now
        result = asdict(self.calibration) if self.calibration else {}
        age = max(0, now - self.calibration.calibrated_mono) if self.calibration else None
        state = "unsynced" if age is None else "stale" if age > 60 else "synced"
        result.update(
            state="syncing" if self.syncing else state,
            boot_id=self.boot_id,
            age_s=age,
            error=self.error,
            wall_clock_step_s=time.time() - time.monotonic() - self.wall_delta,
            monotonic_correction_us=self.monotonic_correction_us,
        )
        if age is not None:
            # Conservative holdover allowance (1000 ppm), not a hardware specification.
            result["uncertainty_us"] += age * 1000 + self.monotonic_correction_us
        return result

    def calibrate(self, probes):
        """Select least network delay, then fit drift across spaced calibrations.

        Probe fields are host monotonic seconds (h0/h1), device microseconds
        (d2/d3), and boot_id. T3 is an application enqueue timestamp, not radio TX.
        """
        valid = []
        for p in probes:
            if p["boot_id"] != self.boot_id or p["d3"] < p["d2"] or p["h1"] < p["h0"]:
                continue
            delay = p["h1"] - p["h0"] - self.slope * (p["d3"] - p["d2"]) / 1e6
            if delay < -2 / 32768 or delay > 2:
                continue
            valid.append((max(0, delay), p))
        if not valid:
            raise ValueError("No valid four-timestamp probes for the current boot")
        delay, best = min(valid, key=lambda item: item[0])
        x, y = (best["d2"] + best["d3"]) / 2e6, (best["h0"] + best["h1"]) / 2
        # Manual bursts must not overweight one instant in the long-term drift fit.
        if not self.active_points or x - self.active_points[-1][0] >= 10:
            self.active_points.append((x, y, delay))
        drift = None
        residual = 0.0
        if len(self.active_points) >= 3 and x - self.active_points[0][0] >= 60:
            weights = [1 / max(p[2], 0.001) ** 2 for p in self.active_points]
            total = sum(weights)
            xm = sum(w * p[0] for w, p in zip(weights, self.active_points)) / total
            ym = sum(w * p[1] for w, p in zip(weights, self.active_points)) / total
            den = sum(w * (p[0] - xm) ** 2 for w, p in zip(weights, self.active_points))
            slope = (
                sum(w * (p[0] - xm) * (p[1] - ym) for w, p in zip(weights, self.active_points))
                / den
            )
            self.slope = max(0.999, min(1.001, slope))
            drift = (self.slope - 1) * 1e6
            residual = max(abs(p[1] - (y + self.slope * (p[0] - x))) for p in self.active_points)
        self.offset = y - self.slope * x
        self.calibration_id += 1
        self.calibration = ClockSync(
            (x - y) * 1e6,
            delay * 1e6,
            "four_timestamp",
            self.boot_id,
            self.calibration_id,
            self.slope,
            self.offset,
            self.wall_delta,
            max(p["h1"] for _, p in valid),
            (delay / 2 + 2 / 32768 + residual) * 1e6,
            drift,
            tuple(dict(p, selected=p is best) for _, p in valid),
        )
        self.error = None
        return self.calibration

    def observe(self, t_dev_us, arrival):
        """Passive synchronization from a device time and its monotonic arrival."""
        if self.calibration:
            return  # Arrival queuing must never pull an actively calibrated clock.
        dev = t_dev_us / 1e6
        if self.offset is None:
            self.offset = arrival - self.slope * dev
        # A sample cannot be acquired after its notification arrived. A slow
        # first connection event can bias cold-start offset by hundreds of ms;
        # enforce this upper bound immediately, then slew ordinary updates.
        self.offset = min(self.offset, arrival - self.slope * dev)
        if self.window is None:
            self.window = arrival
        candidate = (dev, arrival)
        if (
            self.lowest is None
            or arrival - self.slope * dev < self.lowest[1] - self.slope * self.lowest[0]
        ):
            self.lowest = candidate
        if arrival - self.window >= 2:
            self.points.append(self.lowest)
            if len(self.points) >= 3:
                x0, y0 = self.points[0]
                xs = [p[0] - x0 for p in self.points]
                ys = [p[1] - y0 for p in self.points]
                xm, ym = sum(xs) / len(xs), sum(ys) / len(ys)
                den = sum((x - xm) ** 2 for x in xs)
                if den:
                    slope = sum((x - xm) * (y - ym) for x, y in zip(xs, ys)) / den
                    slope = min(1.001, max(0.999, slope))
                    new = self.slope * 0.8 + slope * 0.2
                    self.offset += (self.slope - new) * dev
                    self.slope = new
            target = self.lowest[1] - self.slope * self.lowest[0]
            self.offset += max(-0.0005, min(0.0005, target - self.offset))
            self.window, self.lowest = arrival, candidate

    def map(self, t_dev_us):
        """Map to time.time() semantics; ordered samples remain monotonic."""
        if self.offset is None:
            self.observe(t_dev_us, time.monotonic())
        host = self.slope * t_dev_us / 1e6 + self.offset + self.wall_delta
        raw_host = host
        if self.last_dev is not None and t_dev_us >= self.last_dev:
            host = max(host, self.last_host + (1e-6 if t_dev_us > self.last_dev else 0))
        if self.last_dev is None or t_dev_us >= self.last_dev:
            self.last_dev, self.last_host = t_dev_us, host
            self.monotonic_correction_us = max(0, (host - raw_host) * 1e6)
        return host
