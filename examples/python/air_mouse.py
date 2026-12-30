#!/usr/bin/env python3
"""Air mouse: move the Windows pointer with the ring's gyroscope (rate mode).

    python air_mouse.py          # first run starts the axis calibration wizard
    python air_mouse.py --cal    # recalibrate (ring worn differently, other hand)

Global hotkeys (polled with GetAsyncKeyState):
    F8   pointer control on/off (clutch)
    F9   gain down     F10  gain up
    F6   flip X        F7   flip Y (if the calibration came out reversed)
    F5   re-centre the pointer on the screen

Pointer output uses the Win32 SendInput API, so the demo itself runs on
Windows only. The mapping classes (MouseMapper, SegmentIntegrator, BiasTracker)
are plain Python and reusable on any platform.
"""

import argparse
import asyncio
import ctypes
import json
import math
import os
import time
from collections import deque
from ctypes import wintypes

from synosdk import ImuConfig
from synosdk.aio import Ring

DEADBAND_DPS = 1.2  # below this rate (after bias removal) nothing is integrated
CLAMP_PX = 100  # per-sample displacement clamp (bad-frame guard)
GAIN_INIT = 30.0  # px/deg
GAIN_STEP = 1.25  # factor per F9/F10 press
STILL_WIN = 64  # stillness window, about 0.27 s at 240 Hz
STILL_GYRO_STD = 2.0  # dps
STILL_ACC_TOL = 0.05  # g
BIAS_EMA = 0.02


class MouseMapper:
    """Bias-free angular rate to relative pointer motion.

    Deadband, then gain * rate * dt integration, a fractional remainder carried
    to the next sample, and a clamp."""

    def __init__(self, ax_map):
        self.ax = ax_map  # {"x": (axis_idx, sign), "y": (axis_idx, sign)}
        self.fx = 0.0
        self.fy = 0.0

    def reset(self):
        self.fx = 0.0
        self.fy = 0.0

    def feed(self, g, dt, gain):
        wx = g[self.ax["x"][0]] * self.ax["x"][1]
        wy = g[self.ax["y"][0]] * self.ax["y"][1]
        if abs(wx) < DEADBAND_DPS:
            wx = 0.0
        if abs(wy) < DEADBAND_DPS:
            wy = 0.0
        self.fx += gain * wx * dt
        self.fy += gain * wy * dt
        dx = int(self.fx)
        dy = int(self.fy)
        self.fx -= dx
        self.fy -= dy
        dx = max(-CLAMP_PX, min(CLAMP_PX, dx))
        dy = max(-CLAMP_PX, min(CLAMP_PX, dy))
        return dx, dy


class SegmentIntegrator:
    """For the calibration wizard: detect one swing and integrate its angle.

    Collection starts when the peak rate exceeds start_thresh; once the rate
    has stayed below it for quiet_s the segment ends and its three integrated
    angles (degrees) are returned. Returns None otherwise."""

    def __init__(self, start_thresh=20.0, quiet_s=0.5):
        self.start_thresh = start_thresh
        self.quiet_s = quiet_s
        self.active = False
        self.quiet_t = 0.0
        self.acc = [0.0, 0.0, 0.0]

    def feed(self, g, dt):
        mag = max(abs(v) for v in g)
        if not self.active:
            if mag <= self.start_thresh:
                return None
            self.active = True
            self.quiet_t = 0.0
            self.acc = [0.0, 0.0, 0.0]
        for i in range(3):
            self.acc[i] += g[i] * dt
        if mag <= self.start_thresh:
            self.quiet_t += dt
            if self.quiet_t >= self.quiet_s:
                self.active = False
                return list(self.acc)
        else:
            self.quiet_t = 0.0
        return None


def pick_axis(segments, exclude=None):
    """Choose the gyro axis from several swing integrals: (axis_idx, sign).

    The axis is the one with the largest sum of |integral| over the segments,
    which is direction independent: swinging out and coming back are two
    segments of opposite sign, and a plain sum would cancel them and let a
    coupled axis win. The sign comes from the first segment only: the wizard
    asks for the first swing in the prompted direction, so the return stroke
    affects the axis choice but not the direction."""
    score = [0.0, 0.0, 0.0]
    for s in segments:
        for i in range(3):
            score[i] += abs(s[i])
    best = None
    for i in range(3):
        if i == exclude:
            continue
        if best is None or score[i] > score[best]:
            best = i
    return best, (1 if segments[0][best] >= 0 else -1)


class BiasTracker:
    """Track the gyro bias with an EMA while the ring is still.

    Still means low gyro variance and |a| close to 1 g. Variance does not
    depend on the bias, so stillness is detected however large the bias is.
    The first still window locks the bias directly (bias_ok)."""

    def __init__(self):
        self.bias = [0.0, 0.0, 0.0]
        self.bias_ok = False
        self.still = False
        self._win = deque(maxlen=STILL_WIN)

    def feed(self, g, anorm):
        self._win.append((g[0], g[1], g[2], anorm))
        if len(self._win) < STILL_WIN:
            self.still = False
            return
        n = len(self._win)
        means = [sum(s[i] for s in self._win) / n for i in range(4)]
        gstd = [
            math.sqrt(max(0.0, sum(s[i] * s[i] for s in self._win) / n - means[i] ** 2))
            for i in range(3)
        ]
        self.still = max(gstd) < STILL_GYRO_STD and abs(means[3] - 1.0) < STILL_ACC_TOL
        if not self.still:
            return
        if not self.bias_ok:
            self.bias = means[:3]
            self.bias_ok = True
        else:
            for i in range(3):
                self.bias[i] += BIAS_EMA * (means[i] - self.bias[i])


# ---------------------------------------------------------------- Win32 IO
VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10 = 0x74, 0x75, 0x76, 0x77, 0x78, 0x79
MOUSEEVENTF_MOVE = 0x0001
INPUT_MOUSE = 0
CAL_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "air_mouse_cal.json")


class _MOUSEINPUT(ctypes.Structure):
    _fields_ = [
        ("dx", wintypes.LONG),
        ("dy", wintypes.LONG),
        ("mouseData", wintypes.DWORD),
        ("dwFlags", wintypes.DWORD),
        ("time", wintypes.DWORD),
        ("dwExtraInfo", ctypes.c_size_t),
    ]


class _INPUT(ctypes.Structure):
    class _U(ctypes.Union):
        _fields_ = [("mi", _MOUSEINPUT)]

    _anonymous_ = ("u",)
    _fields_ = [("type", wintypes.DWORD), ("u", _U)]


def send_move(dx, dy):
    inp = _INPUT(type=INPUT_MOUSE)
    inp.mi = _MOUSEINPUT(dx, dy, 0, MOUSEEVENTF_MOVE, 0, 0)
    ctypes.windll.user32.SendInput(1, ctypes.byref(inp), ctypes.sizeof(_INPUT))


def center_cursor():
    """Put the pointer at the centre of the primary screen (absolute)."""
    w = ctypes.windll.user32.GetSystemMetrics(0)  # SM_CXSCREEN
    h = ctypes.windll.user32.GetSystemMetrics(1)  # SM_CYSCREEN
    ctypes.windll.user32.SetCursorPos(w // 2, h // 2)


def key_pressed(vk):
    return bool(ctypes.windll.user32.GetAsyncKeyState(vk) & 0x8000)


# ---------------------------------------------------------------- SDK stream
ODR = 240
BATCH = 2

S = {
    "enabled": False,
    "gain": GAIN_INIT,
    "mode": "run",
    "flip": [1, 1],
    "seq": -1,
    "drops": 0,
    "nsamp": 0,
    "rate": 0.0,
}
bias = BiasTracker()
mapper = None  # MouseMapper, set once a calibration is loaded
seg = SegmentIntegrator()
cal_segments = []
_rate_t0 = time.monotonic()
_rate_n = 0
_last_dev_us = None


def on_imu(b):
    """Batch callback: runs on the event loop for every notification."""
    global _rate_t0, _rate_n, _last_dev_us
    if b.stream_boundary:
        _last_dev_us = None
    if not b.stream_boundary and S["seq"] >= 0 and b.seq != S["seq"] + 1:
        S["drops"] += 1
    S["seq"] = b.seq
    for smp in b.samples:
        dt = (
            (smp.t_dev_us - _last_dev_us) / 1e6
            if _last_dev_us is not None
            else 1.0 / (b.odr_hz or ODR)
        )
        _last_dev_us = smp.t_dev_us
        if not 0 < dt < 0.1:
            continue
        g = smp.gyro_dps
        anorm = math.hypot(*smp.accel_g)
        bias.feed(g, anorm)
        S["nsamp"] += 1
        _rate_n += 1
        if S["mode"] == "cal":
            r = seg.feed(g, dt)
            if r:
                cal_segments.append(r)
            continue
        if not (S["enabled"] and bias.bias_ok and mapper):
            continue
        gb = tuple(g[i] - bias.bias[i] for i in range(3))
        dx, dy = mapper.feed(gb, dt, S["gain"])
        dx *= S["flip"][0]
        dy *= S["flip"][1]
        if dx or dy:
            send_move(dx, dy)
    now = time.monotonic()
    if now - _rate_t0 >= 1.0:
        S["rate"] = _rate_n / (now - _rate_t0)
        _rate_t0 = now
        _rate_n = 0


# ---------------------------------------------------------------- hotkeys / UI
def _toggle():
    S["enabled"] = not S["enabled"]
    if mapper:
        mapper.reset()
    print(f"\n[F8] pointer {'ON' if S['enabled'] else 'OFF'}")


def _gain(mult):
    S["gain"] = max(1.0, min(300.0, S["gain"] * mult))
    print(f"\n[gain] {S['gain']:.1f} px/deg")


def _center():
    center_cursor()
    if mapper:
        mapper.reset()
    print("\n[F5] cursor centered")


def _flip(i, name):
    S["flip"][i] = -S["flip"][i]
    print(f"\n[flip] {name} -> {S['flip'][i]:+d}")


async def keys_task():
    prev = {}
    acts = {
        VK_F5: _center,
        VK_F8: _toggle,
        VK_F9: lambda: _gain(1.0 / GAIN_STEP),
        VK_F10: lambda: _gain(GAIN_STEP),
        VK_F6: lambda: _flip(0, "X"),
        VK_F7: lambda: _flip(1, "Y"),
    }
    while True:
        for vk, fn in acts.items():
            down = key_pressed(vk)
            if down and not prev.get(vk):
                fn()
            prev[vk] = down
        await asyncio.sleep(0.015)


async def status_task():
    while True:
        await asyncio.sleep(1.0)
        if S["mode"] != "run":
            continue
        state = "ON " if S["enabled"] else "off"
        cal = "ok" if bias.bias_ok else "WAIT-STILL"
        print(
            f"\r[{state}] gain={S['gain']:5.1f}  rate={S['rate']:5.1f}sps  "
            f"drops={S['drops']}  bias={cal}   ",
            end="",
            flush=True,
        )
        if S["enabled"] and not bias.bias_ok:
            print("\n(hold the ring still for a moment: the pointer moves once the bias is locked)")


# ---------------------------------------------------------------- calibration
async def calibrate(client):
    """Axis wizard: two swings per direction; the largest integral is that screen axis."""
    global mapper
    ax_map = {}
    used = None
    print("\n=== Axis calibration (run with --cal after changing how the ring is worn) ===")
    for name, prompt, invert in (("x", "RIGHT", False), ("y", "UP", True)):
        print(
            f"\n>>> Swing your hand {prompt} first (as if moving a mouse), pause half a second, "
            "then return naturally; once or twice ..."
        )
        cal_segments.clear()
        seg.active = False
        S["mode"] = "cal"
        while len(cal_segments) < 2:
            if not client.is_connected:
                S["mode"] = "run"
                raise ConnectionError("BLE dropped during calibration")
            await asyncio.sleep(0.05)
        idx, sign = pick_axis(cal_segments, exclude=used)
        if invert:
            sign = -sign  # screen Y grows downwards, so "up" is -Y
        ax_map[name] = [idx, sign]
        used = idx
        score = [round(sum(abs(s[i]) for s in cal_segments), 1) for i in range(3)]
        print(f"    {name.upper()} = gyro[{idx}] sign={sign:+d} (|integral| sums: {score})")
    S["mode"] = "run"
    with open(CAL_PATH, "w", encoding="utf-8") as f:
        json.dump(ax_map, f)
    print(f"Saved {CAL_PATH}")
    mapper = MouseMapper({k: tuple(v) for k, v in ax_map.items()})


def load_cal():
    global mapper
    if not os.path.exists(CAL_PATH):
        return False
    with open(CAL_PATH, encoding="utf-8") as f:
        raw = json.load(f)
    mapper = MouseMapper({k: tuple(v) for k, v in raw.items()})
    print(f"Loaded calibration {CAL_PATH}: {raw}")
    return True


# ---------------------------------------------------------------- main
async def run(args):
    need_cal = args.cal or not load_cal()
    transport = None
    if args.hub:
        from synosdk.aio import HubTransport

        transport = HubTransport(args.hub)
    async with Ring.connect(serial=args.serial, transport=transport) as ring:
        print(f"Connected to {ring.info.name} ({ring.info.serial}). F8 toggles the pointer.")
        # maxsize=0: every batch is handled in the callback, nothing is queued.
        config = ImuConfig(odr_hz=ODR, batch_size=BATCH)
        async with ring.stream_imu(config, maxsize=0) as stream:
            stream.on_batch(on_imu)
            tasks = [
                asyncio.create_task(keys_task()),
                asyncio.create_task(status_task()),
            ]
            try:
                if need_cal:
                    await calibrate(ring)
                await asyncio.gather(*tasks)
            finally:
                for task in tasks:
                    task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
                if mapper:
                    mapper.reset()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--cal", action="store_true", help="force the axis calibration wizard")
    ap.add_argument("--serial", help="connect to the ring with this serial number")
    ap.add_argument("--hub", help="use a running Hub, e.g. ws://localhost:8765")
    args = ap.parse_args()
    if os.name != "nt":
        raise SystemExit("air_mouse.py moves the pointer through Win32 SendInput: Windows only.")
    try:
        asyncio.run(run(args))
    except KeyboardInterrupt:
        print("\nbye")


if __name__ == "__main__":
    main()
