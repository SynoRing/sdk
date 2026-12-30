"""Diagnostic tier: supply monitor, frozen v1 power evidence fixtures, device logs."""

import asyncio
import json
import logging

import pytest
from fakes import FakeTransport

import synosdk
from synosdk import codec, diagnostics
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.diagnostics import (
    BootDiagnostics,
    Diagnostics,
    PowerCheckpoint,
    PowerDiagnostics,
    SupplyMonitor,
)
from synosdk.recording.binary import BinaryWriter, read_binary
from synosdk.recording.jsonl import JsonlWriter, rows
from synosdk.recording.reader import read_frames, read_rows, status_from_dict


def test_diagnostics_are_not_part_of_the_top_level_api():
    for name in diagnostics.__all__:
        assert not hasattr(synosdk, name), name
        assert name not in synosdk.__all__
    assert "unstable" in diagnostics.__doc__.lower()


# --- battery and supply monitor ------------------------------------------------


def test_battery_percent_zero_on_the_wire_means_unknown():
    assert codec.status(pb.DeviceStatus().SerializeToString()).battery.percent is None
    status = codec.status(pb.DeviceStatus(battery_pct=1, charging=True).SerializeToString())
    assert status.battery.percent == 1 and status.battery.charging
    assert codec.status(pb.DeviceStatus(battery_pct=100).SerializeToString()).battery.percent == 100
    assert status_from_dict(codec.json_value(status)) == status


def test_supply_monitor_without_valid_input_is_unknown_not_healthy():
    status = codec.status(pb.DeviceStatus(charging=True).SerializeToString())
    supply = status.diagnostics.supply
    assert supply == SupplyMonitor()
    assert supply.low is None and supply.supply_mv is None and supply.pmic_uvlo is None
    assert not hasattr(status.battery, "low")


def test_low_warning_survives_invalid_reads_and_json_roundtrip():
    p = pb.DeviceStatus(supply_monitor=pb.SupplyMonitor(low=True, warning_sources=3))
    status = codec.status(p.SerializeToString())
    supply = status.diagnostics.supply
    assert supply.low is True
    assert supply.supply_mv is None
    assert supply.pmic_uvlo is None
    assert supply.warning_sources == 3
    assert status_from_dict(codec.json_value(status)) == status


def test_supply_measurements_are_not_cell_voltage():
    p = pb.DeviceStatus(
        supply_monitor=pb.SupplyMonitor(
            supply_valid=True, supply_mv=2995, pmic_valid=True, pmic_uvlo=False
        )
    )
    status = codec.status(p.SerializeToString())
    supply = status.diagnostics.supply
    assert supply.low is False
    assert supply.supply_mv == 2995
    assert supply.pmic_uvlo is False
    assert status.battery.percent is None
    p.supply_monitor.supply_valid = False
    p.supply_monitor.pmic_valid = False
    assert codec.status(p.SerializeToString()).diagnostics.supply.low is None


def test_binary_recording_preserves_warning(tmp_path):
    p = pb.DeviceStatus(
        supply_monitor=pb.SupplyMonitor(
            low=True, supply_mv=2860, supply_valid=True, warning_sources=1
        )
    )
    path = tmp_path / "warning.bin"
    writer = BinaryWriter(path, {"t0_host": 1.0})
    writer.packet("status", p.SerializeToString(), 2.0)
    writer.close()
    record = list(read_binary(path))[1]
    assert record.status == p
    assert codec.status(record.status.SerializeToString()).diagnostics.supply.low is True


# --- power diagnostics ---------------------------------------------------------


def diagnostic_fixture(case="A"):
    """Wire fixtures A to F of the power-diagnostics contract (schema version 1)."""
    values = {
        "A": (10, [1, 0, 0, 0, 0, 0, 0, 144, 0, 0, 64], 0, 5, 36, 1),
        "B": (11, [33, 0, 0, 32, 0, 0, 0, 144, 0, 0, 64], 32, 3, 44, 2),
        "C": (12, [1, 32, 0, 0, 32, 0, 0, 144, 0, 0, 64], 8224, 6, 4132, 3),
        "D": (10, [1, 0, 0, 0, 0, 0, 0, 144, 0, 0, 64], 0, 5, 36, 1),
        "E": (13, [0, 0, 0, 0, 0, 0, 0, 144, 0, 0, 64], 8224, 0, 786468, 4),
        "F": (13, [], 8224, 0, 786468, 4),
    }
    seq, raw, history, charge, reason, transition = values[case]
    p = pb.DeviceStatus(
        boot_id=42,
        charging=case in "ACD",
        vin_present=case in "ABCD",
        charge_done=case == "B",
        uptime_ms=seq * 1000 + 2,
    )
    p.power_diagnostics.CopyFrom(
        pb.PowerDiagnostics(
            schema_version=1,
            sample_seq=seq,
            t_dev_us=seq * 1_000_000,
            t_dev_end_us=seq * 1_000_000 + 2000,
            raw_registers=bytes(raw),
            register_valid_mask=2030 if case in "EF" else 2047,
            io_error=-5 if case in "EF" else 0,
            io_error_count=2 if case in "EF" else 0,
            flags_since_boot=history,
            history_complete=case not in "EF",
            input_state=0 if case in "EF" else 1,
            charge_state=charge,
            reason_mask=reason,
            transition_seq=transition,
            raw_presence=1 if case == "F" else 2,
        )
    )
    if case == "A":
        p.power_diagnostics.boot.CopyFrom(
            pb.BootDiagnostics(
                resetreas_valid=True,
                gpio_latch_valid_mask=3,
                capture_stage=1,
                previous_checkpoint=pb.PowerCheckpoint(
                    boot_id=41, checkpoint_seq=99, t_dev_us=9000000, kind=2, source=2
                ),
            )
        )
    return p


@pytest.mark.parametrize("case", list("ABCDEF"))
def test_contract_fixtures(case):
    p = diagnostic_fixture(case)
    value = codec.status(p.SerializeToString())
    assert isinstance(value.diagnostics, Diagnostics)
    diag = value.diagnostics.power
    actual = codec.json_value(value)["diagnostics"]["power"]
    assert set(actual) == {f.name for f in pb.PowerDiagnostics.DESCRIPTOR.fields}
    assert actual["t_dev_us"] == str(p.power_diagnostics.t_dev_us)
    assert actual["t_dev_end_us"] == str(p.power_diagnostics.t_dev_end_us)
    assert actual["input_state"] == {
        "code": 0 if case in "EF" else 1,
        "name": "POWER_INPUT_UNKNOWN" if case in "EF" else "POWER_INPUT_VALID",
    }
    assert (
        actual["charge_state"]["name"]
        == {
            "A": "POWER_CHARGE_POSSIBLE_CHARGING",
            "B": "POWER_CHARGE_DONE_REPORTED",
            "C": "POWER_CHARGE_FAULT_UNRESOLVED",
            "D": "POWER_CHARGE_POSSIBLE_CHARGING",
            "E": "POWER_CHARGE_UNKNOWN",
            "F": "POWER_CHARGE_UNKNOWN",
        }[case]
    )
    assert actual["raw_registers"] == (
        None if case == "F" else list(p.power_diagnostics.raw_registers)
    )
    assert not diag.contract_errors
    if case in "EF":
        assert diag.register(0) is None and diag.register(4) is None
        assert diag.register(1) == (None if case == "F" else 0)
        assert diag.register_valid_mask == 2030
    if case == "A":
        assert isinstance(diag.boot, BootDiagnostics)
        assert isinstance(diag.boot.previous_checkpoint, PowerCheckpoint)
        assert diag.boot.resetreas_valid and diag.boot.resetreas_raw == 0
        assert actual["boot"]["previous_checkpoint"]["boot_id"] == "41"


def test_absent_and_present_zero_power_diagnostics():
    absent = codec.status(pb.DeviceStatus().SerializeToString())
    assert absent.diagnostics.power is None
    assert codec.json_value(absent)["diagnostics"]["power"] is None
    assert status_from_dict(codec.json_value(absent)) == absent
    p = pb.DeviceStatus()
    p.power_diagnostics.SetInParent()
    present = codec.status(p.SerializeToString())
    assert present.diagnostics.power == PowerDiagnostics()
    assert codec.json_value(present)["diagnostics"]["power"]["charge_state"] == {
        "code": 0,
        "name": "POWER_CHARGE_UNKNOWN",
    }
    assert status_from_dict(codec.json_value(present)) == present
    assert "diagnostics" not in codec.json_value(present.battery)


def test_present_zero_boot_checkpoint():
    p = pb.DeviceStatus()
    p.power_diagnostics.boot.previous_checkpoint.SetInParent()
    value = codec.status(p.SerializeToString())
    assert value.diagnostics.power.boot == BootDiagnostics(previous_checkpoint=PowerCheckpoint())
    assert status_from_dict(codec.json_value(value)) == value


@pytest.mark.parametrize("outcome", [0, 1, 2, 3, 4, 123])
def test_checkpoint_all_fields_and_unknown_enum_uint64(outcome):
    p = diagnostic_fixture()
    d = p.power_diagnostics
    d.t_dev_us = (1 << 64) - 2
    d.t_dev_end_us = (1 << 64) - 1
    d.charge_state = 123
    d.input_state = 124
    d.reason_mask = 0xFFFFFFFF
    d.register_valid_mask = 0xFFFFFFFF
    d.boot.resetreas_raw = 0xFFFFFFFF
    d.boot.resetreas_valid = False
    d.boot.gpio_latch_p0 = 12
    d.boot.gpio_latch_p1 = 34
    d.boot.gpio_latch_valid_mask = 0x80000003
    d.boot.capture_stage = 125
    cp = d.boot.previous_checkpoint
    cp.boot_id = (1 << 64) - 1
    cp.t_dev_us = (1 << 53) + 1
    cp.checkpoint_seq = 0xFFFFFFFF
    cp.kind = 126
    cp.power_action = 127
    cp.action_outcome = outcome
    cp.action_error = -5
    cp.source = 128
    value = codec.status(p.SerializeToString())
    doc = codec.json_value(value)
    diag = doc["diagnostics"]["power"]
    assert diag["charge_state"] == {"code": 123, "name": None}
    assert diag["input_state"] == {"code": 124, "name": None}
    assert diag["boot"]["capture_stage"] == {"code": 125, "name": None}
    checkpoint = diag["boot"]["previous_checkpoint"]
    assert set(checkpoint) == {f.name for f in pb.PowerCheckpoint.DESCRIPTOR.fields}
    assert checkpoint["boot_id"] == str((1 << 64) - 1)
    assert checkpoint["t_dev_us"] == "9007199254740993"
    assert checkpoint["action_outcome"]["code"] == outcome
    assert checkpoint["action_outcome"]["name"] == (
        None if outcome == 123 else pb.PowerActionOutcome.Name(outcome)
    )
    assert status_from_dict(json.loads(json.dumps(doc))) == value


@pytest.mark.parametrize(
    "version,presence,raw,error",
    [
        (1, 2, bytes(10), "full_raw_length"),
        (1, 2, b"", "full_raw_length"),
        (1, 1, bytes(11), "omitted_raw_nonempty"),
        (1, 99, bytes(11), "unknown_raw_presence"),
        (2, 2, bytes(11), "unsupported_schema_version"),
    ],
)
def test_invalid_raw_retained_never_interpreted(version, presence, raw, error):
    p = diagnostic_fixture()
    p.power_diagnostics.schema_version = version
    p.power_diagnostics.raw_presence = presence
    p.power_diagnostics.raw_registers = raw
    value = codec.status(p.SerializeToString())
    diag = value.diagnostics.power
    assert diag.raw_registers == raw
    assert error in diag.contract_errors
    assert all(diag.register(i) is None for i in range(11))
    assert status_from_dict(codec.json_value(value)) == value


@pytest.mark.parametrize("case", [*"ABCDEF", "absent", "zero", "unknown"])
@pytest.mark.parametrize("fmt", ["jsonl", "bin"])
def test_real_status_recording_readers(tmp_path, case, fmt):
    p = diagnostic_fixture()
    if case in "ABCDEF":
        p = diagnostic_fixture(case)
    elif case == "absent":
        p.ClearField("power_diagnostics")
    elif case == "zero":
        p.power_diagnostics.Clear()
        p.power_diagnostics.SetInParent()
    else:
        p.power_diagnostics.charge_state = 123
        p.power_diagnostics.t_dev_us = (1 << 64) - 2
        p.power_diagnostics.t_dev_end_us = (1 << 64) - 1
    raw = p.SerializeToString()
    decoded = codec.status(raw)
    header = {"t0_host": 123.25, "status": codec.json_value(decoded)}
    path = tmp_path / f"status.{fmt}"
    if fmt == "bin":
        writer = BinaryWriter(path, header)
        writer.packet("status", raw, 124.75, t_arrival_mono=10.5, t_arrival_host=124.75)
    else:
        writer = JsonlWriter(path, header)
        for row in rows("status", decoded):
            writer.write({**row, "t_host": 124.75})
    writer.close()
    frames = list(read_frames(path))
    assert status_from_dict(frames[0]["hdr"]["status"]) == decoded
    assert frames[1] == ("status", decoded, 124.75)
    if fmt == "bin":
        row = list(read_rows(path))[1]
        assert row["protobuf"] == raw
        assert row["t_arrival_mono"] == 10.5
        assert row["t_arrival_host"] == 124.75


# --- device logs ---------------------------------------------------------------


async def test_device_logs_iterate_and_bridge_to_logging(caplog):
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=None) as ring:
        logs = diagnostics.logs(ring)
        first = asyncio.ensure_future(anext(logs))
        await asyncio.sleep(0.01)
        with caplog.at_level(logging.DEBUG, logger="synosdk.device"):
            await t.emit(
                "event", pb.Event(log=pb.LogMessage(level=pb.LOG_WRN, t_ms=12, text="low supply"))
            )
            message = await asyncio.wait_for(first, 1)
        assert message == diagnostics.LogMessage(2, 12, "low supply")
        bridged = [r for r in caplog.records if r.name == "synosdk.device"]
        assert [(r.levelno, r.getMessage()) for r in bridged] == [(logging.WARNING, "low supply")]
        await logs.aclose()
        assert not hasattr(ring, "logs")
