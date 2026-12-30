"""Write the reference bytes and decoded values the TypeScript codec is tested against.

Everything in test/fixtures/golden.json is produced by the Python SDK in this
repository (../python), the reference implementation: command bytes, decoded
models, per-sample timestamps and the device-to-host clock mapping. The
TypeScript tests replay the same inputs and must arrive at the same values.

    python -B scripts/gen-fixtures.py

Needs the Python SDK's runtime dependency (protobuf). Rerun after a change to
the protocol or to the Python SDK's decoding, and review the diff.
"""

import json
import random
import struct
import sys
from dataclasses import asdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT.parent / "python" / "src"))

from synosdk import codec  # noqa: E402
from synosdk._proto import synoring_pb2 as pb  # noqa: E402
from synosdk.clock import DeviceClock  # noqa: E402
from synosdk.types import CustomProfile, ImuConfig, PowerPolicy, TouchConfig  # noqa: E402

ARRIVAL_S = 12.5


def camel(name):
    head, *rest = name.split("_")
    return head + "".join(part.title() for part in rest)


def camel_keys(value):
    if isinstance(value, dict):
        return {camel(k): camel_keys(v) for k, v in value.items()}
    if isinstance(value, list):
        return [camel_keys(v) for v in value]
    return value


def boot(value):
    """The TypeScript models report a zero boot identity as null."""
    return None if value in (None, "0" * 16) else value


def reference_clock():
    """A clock whose host times are on the monotonic scale, so that they do not depend on when this runs."""
    clock = DeviceClock()
    clock.wall_delta = 0.0
    return clock


def info_case(label, message):
    data = message.SerializeToString()
    info = codec.info(data, address="AA:BB")
    model = codec.json_value(info)
    model.pop("manufacturer")  # From the Device Information Service, which the TypeScript SDK does not read.
    model["address"] = model.pop("ble_address")
    model["protocol"] = info.protocol
    model["boot_id"] = boot(model["boot_id"])
    return {"label": label, "hex": data.hex(), "expected": camel_keys(model)}


def checkpoint(model):
    if model is None:
        return None
    model["boot_id"] = boot(f"{int(model['boot_id']):016x}")
    model["t_dev_us"] = int(model["t_dev_us"])
    return model


def power_diagnostics(model):
    if model is None:
        return None
    model["t_dev_us"] = int(model["t_dev_us"])
    model["t_dev_end_us"] = int(model["t_dev_end_us"])
    if model["boot"] is not None:
        model["boot"]["previous_checkpoint"] = checkpoint(model["boot"]["previous_checkpoint"])
    return model


def status_case(label, message):
    data = message.SerializeToString()
    status = codec.status(data)
    model = codec.json_value(status)
    model["uptime_ms"] = round(model.pop("uptime") * 1000)
    model["power"].pop("state")  # Constant "ACTIVE" in the Python SDK.
    model["boot_id"] = boot(model["boot_id"])
    model["diagnostics"]["power"] = power_diagnostics(model["diagnostics"]["power"])
    power = status.diagnostics.power
    return {
        "label": label,
        "hex": data.hex(),
        "expected": camel_keys(model),
        "contractErrors": None if power is None else list(power.contract_errors),
        "registers": None if power is None else [power.register(i) for i in range(11)],
    }


def imu_case(label, message, config, force_boundary=False, qvar=False):
    data = message.SerializeToString()
    clock = reference_clock()
    batch = codec.imu(data, config, clock, ARRIVAL_S, force_boundary, qvar=qvar)
    expected = {
        "tDevUs": batch.t_dev_us,
        "seq": batch.seq,
        "odrHz": batch.odr_hz,
        "streamBoundary": batch.stream_boundary,
        "bootId": boot(batch.boot_id),
        "calibrationId": batch.calibration_id,
        "samples": [
            {
                "tDevUs": s.t_dev_us,
                "accelG": list(s.accel_g),
                "gyroDps": list(s.gyro_dps),
                "orientation": None if s.orientation is None else list(s.orientation),
                "qvarMv": s.qvar_mv,
            }
            for s in batch.samples
        ],
    }
    return {
        "label": label,
        "hex": data.hex(),
        "config": camel_keys(asdict(config)),
        "forceBoundary": force_boundary,
        "qvar": qvar,
        "expected": expected,
        # Host times in seconds, on the scale the arrival time is given in.
        "hostS": [s.t_host for s in batch.samples],
        "batchHostS": batch.t_host,
    }


def touch_case(label, message):
    data = message.SerializeToString()
    clock = reference_clock()
    frame = codec.touch(data, clock, ARRIVAL_S)
    expected = {
        "tDevUs": frame.t_dev_us,
        "active": frame.active,
        "position": frame.position,
        "sensors": list(frame.sensors),
        "bootId": boot(frame.boot_id),
        "calibrationId": frame.calibration_id,
    }
    return {
        "label": label,
        "hex": data.hex(),
        "expected": expected,
        "hostS": frame.t_host,
    }


def event_case(label, message, expected):
    data = message.SerializeToString()
    kind, _ = codec.event(data)
    assert camel(kind) == expected["kind"], (kind, expected)
    return {"label": label, "hex": data.hex(), "expected": expected}


def command_case(label, req_id, name, values, body):
    """`values` is what the Python session passes to codec.command; `body` is the TypeScript equivalent."""
    return {"label": label, "reqId": req_id, "body": body, "hex": codec.command(req_id, name, values).hex()}


def quats(*xyz):
    return b"".join(struct.pack("<hhh", *q) for q in xyz)


CAPS = pb.Capabilities(
    odr_hz=[30, 60, 120, 240, 480, 960], accel_fs_g=[2, 4, 8, 16], gyro_fs_dps=[250, 500, 1000, 2000],
    batch_min=1, batch_max=12, profiles=[0, 1, 2, 3, 4], ota=True,
    hard_reset_on_battery=False, ship_on_battery=True,
    orientation=True, orientation_max_hz=480, qvar=True,
)

infos = [
    info_case("full", pb.DeviceInfo(
        proto_version=101, serial="0123456789ABCDEF", model="SynoRing", hw_revision="r4", fw_version="0.2.0",
        imu=pb.SensorInfo(model="LSM6DSV16BX", id=0x71, present=True),
        touch=pb.SensorInfo(model="touch", id=0x67, present=True, electrodes=6),
        caps=CAPS, name="SynoRing_戒指", boot_id=0xFEDCBA9876543210,
    )),
    info_case("protocol 0.1.0, no caps, no boot id", pb.DeviceInfo(
        proto_version=100, serial="OLD", model="SynoRing", hw_revision="r3", fw_version="0.1.0",
    )),
    info_case("a later protocol, no orientation", pb.DeviceInfo(
        proto_version=10203, serial="NEW", caps=pb.Capabilities(odr_hz=[240], batch_min=2, batch_max=8, profiles=[0, 1]),
        boot_id=1,
    )),
]

statuses = [
    status_case("charging with supply monitor", pb.DeviceStatus(
        battery_pct=78, charging=True, fw_version="0.2.0", uptime_ms=123456, streaming=True,
        odr_hz=240, accel_fs_g=4, gyro_fs_dps=2000, batch_size=2, profile=1,
        conn_interval_us=15000, conn_latency=0, phy=2,
        power=pb.PowerState(wake_reason=1, last_off_reason=0, has_last_off=True),
        vin_present=True, charge_done=False, drops=3,
        supply_monitor=pb.SupplyMonitor(supply_mv=1798, supply_valid=True, pmic_valid=True),
        touch_config=pb.TouchConfig(enter_threshold=180, hold_threshold=140, noise_floor=50,
                                    release_ms=40, sensitivity=3),
        boot_id=0x0000000000ABCDEF,
    )),
    status_case("per-electrode touch tuning, orientation on", pb.DeviceStatus(
        battery_pct=61, uptime_ms=42, odr_hz=480, accel_fs_g=4, orientation=True,
        gyro_fs_dps=2000, batch_size=8, conn_interval_us=45000, conn_latency=30, phy=2,
        touch_config=pb.TouchConfig(enter_threshold=128, hold_threshold=89, noise_floor=32,
                                    release_ms=40, sensitivity=2,
                                    electrode_sensitivity_offset=[-1, -1, 0, 0, 0, 1],
                                    electrode_gain_pct=[222, 100, 125, 100, 25, 400]),
    )),
    status_case("no estimate, empty supply monitor", pb.DeviceStatus(
        battery_pct=0, supply_monitor=pb.SupplyMonitor(),
        odr_hz=480, accel_fs_g=16, gyro_fs_dps=250, batch_size=12, profile=2,
        conn_interval_us=30000, phy=1,
    )),
    status_case("low battery, shipped, long uptime", pb.DeviceStatus(
        battery_pct=1, uptime_ms=2**40,
        supply_monitor=pb.SupplyMonitor(pmic_valid=True, pmic_uvlo=True, low=True, warning_sources=2),
        power=pb.PowerState(wake_reason=3, last_off_reason=1, has_last_off=True),
        odr_hz=120, accel_fs_g=2, gyro_fs_dps=500, batch_size=1, profile=4,
        conn_interval_us=7500, conn_latency=2, phy=2, charge_done=True,
    )),
    status_case("reset without an off record", pb.DeviceStatus(
        battery_pct=55, power=pb.PowerState(wake_reason=4, last_off_reason=2),
    )),
    status_case("empty", pb.DeviceStatus()),
    status_case("power diagnostics, full registers", pb.DeviceStatus(
        battery_pct=40, boot_id=0x1111111111111111,
        power_diagnostics=pb.PowerDiagnostics(
            schema_version=1, sample_seq=7, t_dev_us=5_000_000, raw_registers=bytes(range(16, 27)),
            register_valid_mask=0b10111111101, io_error=-5, io_error_count=2, flags_since_boot=0x01020304,
            history_complete=True, input_state=1, charge_state=5, reason_mask=32 | 4096, transition_seq=9,
            boot=pb.BootDiagnostics(
                resetreas_raw=4, resetreas_valid=True, gpio_latch_p0=1 << 31, gpio_latch_p1=3,
                gpio_latch_valid_mask=3, capture_stage=1,
                previous_checkpoint=pb.PowerCheckpoint(
                    boot_id=0xFEDCBA9876543210, checkpoint_seq=12, t_dev_us=77_000_000, kind=3,
                    power_action=1, action_outcome=2, action_error=-16, source=2),
            ),
            t_dev_end_us=5_000_900, raw_presence=2,
        ),
    )),
    status_case("power diagnostics, omitted registers, unknown codes", pb.DeviceStatus(
        power_diagnostics=pb.PowerDiagnostics(
            schema_version=1, sample_seq=1, input_state=9, charge_state=6, raw_presence=1,
            boot=pb.BootDiagnostics(capture_stage=7),
        ),
    )),
    status_case("power diagnostics, malformed", pb.DeviceStatus(
        power_diagnostics=pb.PowerDiagnostics(schema_version=2, raw_registers=b"\x01\x02", raw_presence=1),
    )),
    status_case("power diagnostics, full but empty", pb.DeviceStatus(
        power_diagnostics=pb.PowerDiagnostics(schema_version=1, raw_presence=2, register_valid_mask=0x7FF),
    )),
]

SAMPLES = [
    pb.ImuSample(ax=100, ay=-200, az=8192, gx=-1, gy=32767, gz=-32768),
    pb.ImuSample(ax=-32768, ay=32767, az=0, gx=143, gy=-143, gz=7),
    pb.ImuSample(ax=1, ay=2, az=3, gx=4, gy=5, gz=6),
]

imus = [
    imu_case("nominal spacing", pb.ImuBatch(
        odr_hz=240, seq=7, samples=SAMPLES, t_dev_us=1_000_000, boot_id=0x1122334455667788,
    ), ImuConfig()),
    imu_case("calibrated spacing, boundary", pb.ImuBatch(
        odr_hz=480, seq=4_000_000_000, samples=SAMPLES, t_dev_us=9_007_199_254_000_000,
        stream_boundary=True, sample_period_us=2083.7, boot_id=1,
    ), ImuConfig(480, 16, 250, 12)),
    imu_case("forced boundary after reconnect", pb.ImuBatch(
        odr_hz=120, seq=1, samples=SAMPLES[:1], t_dev_us=42, boot_id=2,
    ), ImuConfig(120, 2, 500, 1), force_boundary=True),
    # i * period lands exactly on .5: those round to the even integer.
    imu_case("half-way spacing", pb.ImuBatch(
        odr_hz=240, seq=3, samples=SAMPLES + SAMPLES[:1], t_dev_us=10, sample_period_us=2500.5, boot_id=4,
    ), ImuConfig()),
    imu_case("8 g / 1000 dps", pb.ImuBatch(
        odr_hz=240, seq=2, samples=SAMPLES, t_dev_us=5, boot_id=3,
    ), ImuConfig(240, 8, 1000, 3)),
    imu_case("the period wins over the rate", pb.ImuBatch(
        odr_hz=0, seq=2, samples=SAMPLES, t_dev_us=5, sample_period_us=1041.7,
    ), ImuConfig(960, 2, 250, 12)),
    # A ring with a Qvar electrode: raw counts at 78 to the millivolt, either sign, up to the 16-bit limit.
    imu_case("Qvar electrode", pb.ImuBatch(
        odr_hz=240, seq=9, t_dev_us=77, boot_id=5, samples=[
            pb.ImuSample(ax=1, ay=2, az=3, gx=4, gy=5, gz=6, qvar=-2964),
            pb.ImuSample(ax=1, ay=2, az=3, gx=4, gy=5, gz=6, qvar=32767),
            pb.ImuSample(ax=1, ay=2, az=3, gx=4, gy=5, gz=6, qvar=0),
        ],
    ), ImuConfig(), qvar=True),
    imu_case("Qvar counts from a ring without the electrode", pb.ImuBatch(
        odr_hz=240, seq=10, t_dev_us=78, samples=[pb.ImuSample(qvar=156)],
    ), ImuConfig()),
    # Identity, 90 degrees about Z, a general one, and one whose x*x + y*y + z*z exceeds 1 (w clamps to 0).
    imu_case("orientation", pb.ImuBatch(
        odr_hz=480, seq=11, t_dev_us=3_000_000, boot_id=6, samples=SAMPLES + SAMPLES[:1],
        orientation=quats((0, 0, 0), (0, 0, 23170), (16384, -16384, 8192), (32767, 32767, 0)),
    ), ImuConfig(480, 4, 2000, 4, True)),
    imu_case("orientation with the extreme components", pb.ImuBatch(
        odr_hz=960, seq=12, t_dev_us=4_000_000, samples=SAMPLES[:2],
        orientation=quats((-32768, 0, 0), (1, -1, 32767)),
    ), ImuConfig(960, 4, 2000, 2, True)),
    # Not six bytes per sample: no orientation for the whole batch.
    imu_case("orientation of the wrong length", pb.ImuBatch(
        odr_hz=240, seq=13, t_dev_us=5_000_000, samples=SAMPLES, orientation=bytes(12),
    ), ImuConfig(orientation=True)),
    imu_case("no samples", pb.ImuBatch(odr_hz=240, seq=14, t_dev_us=6_000_000, boot_id=7), ImuConfig()),
]

touches = [
    touch_case("touching", pb.TouchFrame(
        active=True, position=437, sensors=[3, 40, 180, 95, -4, 0], t_dev_us=777, boot_id=0xAB,
    )),
    touch_case("released", pb.TouchFrame(active=False, position=-1, sensors=[0, 0, 0, 0, 0, 0], t_dev_us=778)),
    touch_case("active without position", pb.TouchFrame(active=True, position=-1, sensors=[9], t_dev_us=779)),
    touch_case("position without contact", pb.TouchFrame(active=False, position=300, sensors=[-5, 5], t_dev_us=780)),
    touch_case("left edge", pb.TouchFrame(active=True, position=0, sensors=[200, 1, 0, 0, 0, 0], t_dev_us=781)),
    touch_case("right edge", pb.TouchFrame(active=True, position=1000, sensors=[0, 0, 0, 0, 1, 255], t_dev_us=782)),
]

events = [
    event_case("ack ok", pb.Event(ack=pb.Ack(req_id=5)),
               {"kind": "ack", "reqId": 5, "status": 0, "detail": ""}),
    event_case("ack range error", pb.Event(ack=pb.Ack(req_id=4294967295, status=4, detail="odr")),
               {"kind": "ack", "reqId": 4294967295, "status": 4, "detail": "odr"}),
    event_case("log", pb.Event(log=pb.LogMessage(level=2, t_ms=99, text="vdd droop")),
               {"kind": "log", "log": {"level": 2, "tMs": 99, "text": "vdd droop"}}),
    # ci_actual is in 1.25 ms units.
    event_case("profile applied", pb.Event(profile_applied=pb.ProfileApplied(
        profile=1, ci_actual=12, latency_actual=0, phy_actual=2, req_id=9)),
        {"kind": "profileApplied", "reqId": 9, "profile": 1,
         "link": {"connIntervalMs": 12 * 1.25, "latency": 0, "phy": 2}}),
    event_case("profile applied, idle, by the ring itself", pb.Event(profile_applied=pb.ProfileApplied(
        profile=0, ci_actual=36, latency_actual=30, phy_actual=1, req_id=0)),
        {"kind": "profileApplied", "reqId": 0, "profile": 0,
         "link": {"connIntervalMs": 36 * 1.25, "latency": 30, "phy": 1}}),
    event_case("time reply", pb.Event(time_reply=pb.TimeReply(
        req_id=3, t_dev_us=1000, t_dev_tx_us=1180, boot_id=0xDEADBEEF)),
        {"kind": "timeReply", "reqId": 3, "tDevUs": 1000, "tDevTxUs": 1180,
         "bootId": f"{0xDEADBEEF:016x}"}),
]

imu_config = ImuConfig(480, 8, 1000, 12)
imu_orientation = ImuConfig(960, 4, 2000, 10, True)
custom = CustomProfile(batch_size=4, ci_min=6, ci_max=24, latency=3, phy=1, on_tx_full=1,
                       buffer_ms=250, motion_gate_dps=15)
custom_default = CustomProfile()
policy = PowerPolicy(idle_timeout_s=1800, wake_on_touch=True, wake_on_motion=False, low_battery_standby=True)
policy_zero = PowerPolicy(idle_timeout_s=0, wake_on_touch=False, wake_on_motion=True, low_battery_standby=False)
touch_config = TouchConfig(enter_threshold=200, hold_threshold=150, noise_floor=30, release_ms=60, sensitivity=2)
touch_electrodes = TouchConfig(enter_threshold=128, hold_threshold=89, noise_floor=32, release_ms=40, sensitivity=2,
                               electrode_sensitivity_offset=(-1, -1, 0, 0, 0, 1),
                               electrode_gain_pct=(222, 100, 125, 100, 25, 400))


def touch_body(config):
    """The TypeScript request: a list that is not given is left out."""
    body = camel_keys(asdict(config))
    return {k: list(v) if isinstance(v, tuple) else v for k, v in body.items() if v != ()}


commands = [
    command_case("start_stream", 1, "start_stream", None, {"kind": "startStream"}),
    command_case("stop_stream", 2, "stop_stream", None, {"kind": "stopStream"}),
    command_case("get_device_status", 3, "get_device_status", None, {"kind": "getDeviceStatus"}),
    command_case("get_device_time", 4294967295, "get_device_time", None, {"kind": "getDeviceTime"}),
    command_case("set_imu_config", 5, "set_imu_config", asdict(imu_config),
                 {"kind": "setImuConfig", "config": camel_keys(asdict(imu_config))}),
    command_case("set_imu_config with orientation", 20, "set_imu_config", asdict(imu_orientation),
                 {"kind": "setImuConfig", "config": camel_keys(asdict(imu_orientation))}),
    command_case("set_stream_profile idle", 6, "set_stream_profile", {"profile": 0},
                 {"kind": "setStreamProfile", "profile": 0}),
    command_case("set_stream_profile record", 7, "set_stream_profile", {"profile": 2},
                 {"kind": "setStreamProfile", "profile": 2}),
    command_case("set_stream_profile custom", 8, "set_stream_profile",
                 {"custom": asdict(custom), "profile": 4},
                 {"kind": "setStreamProfile", "profile": 4, "custom": camel_keys(asdict(custom))}),
    command_case("set_stream_profile custom defaults", 9, "set_stream_profile",
                 {"custom": asdict(custom_default), "profile": 4},
                 {"kind": "setStreamProfile", "profile": 4, "custom": camel_keys(asdict(custom_default))}),
    command_case("set_device_name", 10, "set_device_name", {"name": "我的戒指 R1"},
                 {"kind": "setDeviceName", "name": "我的戒指 R1"}),
    command_case("power standby", 11, "power", {"action": 0}, {"kind": "power", "action": 0}),
    command_case("power ship", 12, "power", {"action": 1}, {"kind": "power", "action": 1}),
    command_case("power reboot soft", 13, "power", {"action": 2}, {"kind": "power", "action": 2}),
    command_case("power reboot hard", 14, "power", {"action": 3}, {"kind": "power", "action": 3}),
    command_case("set_power_policy", 15, "set_power_policy", asdict(policy),
                 {"kind": "setPowerPolicy", "policy": camel_keys(asdict(policy))}),
    command_case("set_power_policy zeros", 16, "set_power_policy", asdict(policy_zero),
                 {"kind": "setPowerPolicy", "policy": camel_keys(asdict(policy_zero))}),
    command_case("set_touch_config", 17, "set_touch_config", asdict(touch_config),
                 {"kind": "setTouchConfig", "config": touch_body(touch_config)}),
    command_case("set_touch_config per electrode", 19, "set_touch_config", asdict(touch_electrodes),
                 {"kind": "setTouchConfig", "config": touch_body(touch_electrodes)}),
    command_case("recalibrate_touch", 18, "recalibrate_touch", None, {"kind": "recalibrateTouch"}),
]

BOOT = f"{0xB007:016x}"


def passive_case(label, observations):
    """Passive mapping: `observations` are (device microseconds, arrival seconds)."""
    clock = reference_clock()
    clock.set_boot(BOOT)
    mapped = []
    for t_dev_us, arrival in observations:
        clock.observe(t_dev_us, arrival)
        mapped.append(clock.map(t_dev_us))
    return {
        "label": label,
        "bootId": BOOT,
        "observations": [{"tDevUs": t, "arrivalMs": a * 1000} for t, a in observations],
        "hostS": mapped,
    }


def calibration_case(label, rounds, queries):
    """Active calibration: `rounds` are lists of probes, `queries` device times mapped after each round."""
    clock = reference_clock()
    clock.set_boot(BOOT)
    steps = []
    for probes in rounds:
        step = {
            "probes": [
                {"hostSentMs": p["h0"] * 1000, "hostReceivedMs": p["h1"] * 1000, "devReceivedUs": p["d2"],
                 "devSentUs": p["d3"], "bootId": p["boot_id"]}
                for p in probes
            ],
        }
        try:
            sync = clock.calibrate(probes)
        except ValueError as exc:
            step["error"] = str(exc)
        else:
            step["expected"] = {
                "offsetUs": sync.offset_us,
                "rttUs": sync.rtt_us,
                "calibrationId": sync.calibration_id,
                "slope": sync.slope,
                "interceptMs": sync.intercept_s * 1000,
                "calibratedAtMs": sync.calibrated_mono * 1000,
                "uncertaintyUs": sync.uncertainty_us,
                "driftPpm": sync.drift_ppm,
                "selected": [bool(p["selected"]) for p in sync.probes],
            }
            step["hostS"] = [clock.map(t) for t in queries]
        steps.append(step)
    return {"label": label, "bootId": BOOT, "queries": queries, "steps": steps}


def probe(dev_s, host_s, up=0.004, down=0.003, turnaround_us=200, boot_id=BOOT):
    """One round trip around device time `dev_s`, which the host sees at `host_s`."""
    d2 = round(dev_s * 1e6)
    return {"h0": host_s - up, "h1": host_s + turnaround_us / 1e6 + down, "d2": d2, "d3": d2 + turnaround_us,
            "boot_id": boot_id}


def passive_observations(count, step_s, drift, seed):
    rng = random.Random(seed)
    out = []
    for i in range(count):
        dev_s = 3.0 + i * step_s
        delay = 0.002 + rng.random() * 0.03 + (0.3 if i == 0 else 0)  # a slow first connection event
        out.append((round(dev_s * 1e6), 100.0 + dev_s * (1 + drift) + delay))
    return out


def burst(dev_s, drift=150e-6, seed=0):
    """Eight probes 20 ms apart on a ring whose clock runs `drift` slow against the host."""
    rng = random.Random(seed)
    return [
        probe(dev_s + k * 0.02, 50.0 + (dev_s + k * 0.02) * (1 + drift),
              up=0.002 + rng.random() * 0.02, down=0.002 + rng.random() * 0.02)
        for k in range(8)
    ]


clocks = {
    "passive": [
        passive_case("steady stream with jitter and drift", passive_observations(400, 0.05, 200e-6, 1)),
        passive_case("sparse touch frames", passive_observations(40, 0.7, -400e-6, 2)),
        passive_case("a late packet must not step time back",
                     [(1_000_000, 10.0), (1_100_000, 10.4), (1_050_000, 10.41), (1_200_000, 10.2)]),
    ],
    "calibration": [
        calibration_case(
            "drift fit over spaced calibrations",
            [burst(10.0), burst(25.0, seed=1), burst(31.0, seed=2), burst(55.0, seed=3), burst(80.0, seed=4),
             burst(140.0, seed=5)],
            [5_000_000, 80_000_000, 80_000_001, 200_000_000],
        ),
        calibration_case(
            "probes that do not count",
            [
                [probe(1.0, 60.0, boot_id="0" * 15 + "1")],          # another boot
                [dict(probe(1.0, 60.0), d3=999_000)],                # device times out of order
                [probe(1.0, 60.0, up=1.5, down=1.0)],                # more than two seconds
                [probe(1.0, 60.0, up=-0.001, down=0.0)],             # the reply before the request
                [probe(1.0, 60.0, up=0.00001, down=0.00001, turnaround_us=50_000),
                 probe(1.1, 60.1, up=0.0, down=0.0, turnaround_us=0)],
            ],
            [1_000_000, 2_000_000],
        ),
    ],
}

out = ROOT / "test" / "fixtures" / "golden.json"
out.parent.mkdir(parents=True, exist_ok=True)
out.write_text(json.dumps({
    "source": {
        "generator": "scripts/gen-fixtures.py",
        "arrivalMs": ARRIVAL_S * 1000,
    },
    "commands": commands,
    "info": infos,
    "status": statuses,
    "imu": imus,
    "touch": touches,
    "events": events,
    "clock": clocks,
}, ensure_ascii=False, indent=1) + "\n", encoding="utf-8", newline="\n")
print(f"wrote {out.relative_to(ROOT)}: {len(commands)} commands, {len(infos)} info, {len(statuses)} status, "
      f"{len(imus)} imu, {len(touches)} touch, {len(events)} events, "
      f"{len(clocks['passive'])} passive and {len(clocks['calibration'])} calibration clock cases")
