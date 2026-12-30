"""Offline checks of the examples in examples/python (no BLE, no real mouse)."""

import ast
import asyncio
import importlib.util
import random
import sys
from pathlib import Path

import pytest

EXAMPLES = Path(__file__).resolve().parents[2] / "examples" / "python"
pytestmark = pytest.mark.skipif(not EXAMPLES.is_dir(), reason="examples are not in this checkout")


def load(name):
    spec = importlib.util.spec_from_file_location(f"example_{name}", EXAMPLES / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    previous, sys.dont_write_bytecode = sys.dont_write_bytecode, True  # keep examples/ clean
    try:
        spec.loader.exec_module(module)
    finally:
        sys.dont_write_bytecode = previous
    return module


@pytest.fixture(scope="module")
def am():
    return load("air_mouse")


def test_every_example_compiles_and_imports_only_the_public_api():
    names = sorted(path.name for path in EXAMPLES.glob("*.py"))
    assert names == ["air_mouse.py", "dual_rings.py", "print_imu.py"]
    for name in names:
        tree = ast.parse((EXAMPLES / name).read_text(encoding="utf8"), filename=name)
        for node in ast.walk(tree):
            modules = []
            if isinstance(node, ast.Import):
                modules = [alias.name for alias in node.names]
            elif isinstance(node, ast.ImportFrom):
                modules = [node.module]
            for module in modules:
                if module.split(".")[0] == "synosdk":
                    assert module in ("synosdk", "synosdk.aio"), (name, module)


def test_simple_examples_import_without_side_effects():
    assert callable(load("print_imu").main)
    dual = load("dual_rings")
    assert dual.describe("A", None) == "A: waiting"


def test_mapper_direction_and_scale(am):
    m = am.MouseMapper({"x": (2, +1), "y": (1, -1)})
    # gz=30 dps -> x; gy=10 dps with sign -1 -> y
    dx, dy = m.feed((0.0, 10.0, 30.0), dt=0.1, gain=10.0)
    assert dx == 30, dx  # 10 px/deg * 30 dps * 0.1 s = 30 px
    assert dy == -10, dy


def test_mapper_deadband(am):
    m = am.MouseMapper({"x": (2, +1), "y": (1, +1)})
    assert m.feed((0.0, 1.0, 1.1), dt=0.1, gain=100.0) == (0, 0)


def test_mapper_remainder_accumulates(am):
    m = am.MouseMapper({"x": (2, +1), "y": (1, +1)})
    assert m.feed((0.0, 0.0, 6.0), dt=0.1, gain=1.0) == (0, 0)  # 0.6 px kept
    assert m.feed((0.0, 0.0, 6.0), dt=0.1, gain=1.0) == (1, 0)  # 1.2 -> 1, keep 0.2


def test_mapper_clamp(am):
    m = am.MouseMapper({"x": (2, +1), "y": (1, +1)})
    dx, _ = m.feed((0.0, 0.0, 100000.0), dt=1.0, gain=100.0)
    assert dx == am.CLAMP_PX, dx


def test_mapper_reset(am):
    m = am.MouseMapper({"x": (2, +1), "y": (1, +1)})
    m.feed((0.0, 0.0, 6.0), dt=0.1, gain=1.0)  # 0.6 pending
    m.reset()
    assert m.feed((0.0, 0.0, 6.0), dt=0.1, gain=1.0) == (0, 0)


def test_segment_integrator_quiet_returns_none(am):
    s = am.SegmentIntegrator()
    for _ in range(100):
        assert s.feed((0.5, -0.5, 0.2), 0.01) is None


def test_segment_integrator_captures_motion(am):
    s = am.SegmentIntegrator(start_thresh=20.0, quiet_s=0.5)
    out = []
    for _ in range(30):  # 0.3 s turning towards -Y at 60 dps
        r = s.feed((2.0, -60.0, 3.0), 0.01)
        if r:
            out.append(r)
    for _ in range(60):  # 0.6 s at rest ends the segment
        r = s.feed((0.5, 0.5, 0.5), 0.01)
        if r:
            out.append(r)
    assert len(out) == 1, out
    assert abs(out[0][1] - (-18.0)) < 1.0, out[0]  # -60 dps * 0.3 s
    assert abs(out[0][0]) < 2.0 and abs(out[0][2]) < 2.0


def test_pick_axis_single_stroke(am):
    assert am.pick_axis([[1.0, -18.0, 2.0]]) == (1, -1)
    assert am.pick_axis([[5.0, -18.0, 2.0]], exclude=1) == (0, 1)


def test_pick_axis_return_stroke_does_not_cancel(am):
    # Out (+22) and back (-21): a plain sum leaves +1 and the coupled axis
    # (5 + 4 = 9) would win; the sum of |integral| (43 vs 9) still picks the
    # right axis, with the sign of the first segment.
    segs = [[5.0, 22.0, 1.0], [4.0, -21.0, -1.0]]
    assert am.pick_axis(segs) == (1, 1)


def test_pick_axis_sign_from_first_segment(am):
    segs = [[-30.0, 2.0, 1.0], [28.0, -1.0, 0.5]]
    assert am.pick_axis(segs) == (0, -1)


def test_bias_tracker_locks_on_still(am):
    random.seed(7)
    b = am.BiasTracker()
    for _ in range(am.STILL_WIN + 10):  # at rest, with a false -35 dps bias
        b.feed(
            (
                1.9 + random.uniform(-0.5, 0.5),
                -35.0 + random.uniform(-0.5, 0.5),
                -0.2 + random.uniform(-0.5, 0.5),
            ),
            1.0,
        )
    assert b.bias_ok and b.still
    assert abs(b.bias[1] + 35.0) < 1.0, b.bias


def test_bias_tracker_not_still_when_rotating(am):
    random.seed(7)
    b = am.BiasTracker()
    for _ in range(am.STILL_WIN + 10):  # large jitter: moving
        b.feed((random.uniform(-50, 50), 0.0, 0.0), 1.0)
    assert not b.still


def test_io_symbols_exist(am):
    # The IO layer cannot run offline: check the symbols and key codes only.
    assert callable(am.send_move) and callable(am.key_pressed)
    assert am.VK_F8 == 0x77 and am.VK_F9 == 0x78 and am.VK_F10 == 0x79
    assert am.VK_F5 == 0x74 and callable(am.center_cursor)
    assert am.VK_F6 == 0x75 and am.VK_F7 == 0x76
    assert am.CAL_PATH.endswith("air_mouse_cal.json")


def test_calibrate_aborts_on_disconnect(am):
    class FakeClient:
        is_connected = False

    am.S["mode"] = "run"
    with pytest.raises(ConnectionError):
        asyncio.run(am.calibrate(FakeClient()))
    assert am.S["mode"] == "run"


def test_on_imu_feeds_the_mapper_from_sdk_batches(am, monkeypatch):
    from synosdk import codec
    from synosdk._proto import synoring_pb2 as pb
    from synosdk.clock import DeviceClock
    from synosdk.types import ImuConfig

    moves = []
    monkeypatch.setattr(am, "send_move", lambda dx, dy: moves.append((dx, dy)))
    monkeypatch.setattr(am, "mapper", am.MouseMapper({"x": (2, 1), "y": (1, 1)}))
    monkeypatch.setattr(am, "_last_dev_us", None)
    monkeypatch.setitem(am.S, "enabled", True)
    monkeypatch.setitem(am.S, "seq", -1)
    monkeypatch.setattr(am.bias, "bias_ok", True)
    monkeypatch.setattr(am.bias, "bias", [0.0, 0.0, 0.0])
    clock = DeviceClock()
    for seq in range(4):
        raw = pb.ImuBatch(
            odr_hz=240,
            seq=seq,
            t_dev_us=1_000_000 + seq * 8333,
            stream_boundary=seq == 0,
            samples=[pb.ImuSample(az=8197, gz=1000), pb.ImuSample(az=8197, gz=1000)],
        )
        am.on_imu(codec.imu(raw.SerializeToString(), ImuConfig(), clock, 1.0 + seq * 0.008))
    # 70 dps * 30 px/deg * (1/240 s) = 8.75 px per sample, all on X.
    assert len(moves) == 8 and all(dy == 0 for _, dy in moves)
    assert sum(dx for dx, _ in moves) == pytest.approx(8 * 8.75, abs=1)
