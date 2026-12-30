"""Read either recording format."""

import json
from dataclasses import replace
from datetime import timedelta

from .. import codec
from ..clock import DeviceClock
from ..orientation import Quaternion
from ..types import (
    Battery,
    Capabilities,
    DeviceInfo,
    DeviceStatus,
    ImuBatch,
    ImuConfig,
    ImuSample,
    LinkParams,
    PowerCapabilities,
    PowerState,
    SensorInfo,
    StreamProfile,
    TouchConfig,
    TouchFrame,
)
from .binary import MAX_FRAME, read_binary


def timing(row, *, boot_id=None):
    """Timing metadata of a JSON row."""
    return dict(
        boot_id=row.get("boot_id", boot_id),
        calibration_id=row.get("calibration_id", 0),
        t_arrival_mono=row.get("t_arrival_mono"),
        t_arrival_host=row.get("t_arrival_host"),
    )


def sample_from_row(row):
    """Rebuild an ``ImuSample`` from its JSON row."""
    orientation = row.get("orientation")
    return ImuSample(
        row["t_dev_us"],
        row["t_host"],
        tuple(row["accel_g"]),
        tuple(row["gyro_dps"]),
        orientation=Quaternion(*orientation) if orientation else None,
        qvar_mv=row.get("qvar_mv"),
        **timing(row),
    )


def touch_from_row(row):
    """Rebuild a ``TouchFrame`` from its JSON row."""
    return TouchFrame(
        row["t_dev_us"],
        row["t_host"],
        row["active"],
        row["position"],
        tuple(row["sensors"]),
        **timing(row),
    )


def info_from_dict(d):
    c = d["capabilities"]
    caps = Capabilities(
        tuple(c["odr_hz"]),
        tuple(c["accel_fs_g"]),
        tuple(c["gyro_fs_dps"]),
        tuple(c["batch_size"]),
        tuple(StreamProfile(v) for v in c["profiles"]),
        c["ota"],
        PowerCapabilities(**c.get("power", {})),
        c.get("orientation", False),
        c.get("orientation_max_hz", 0),
        c.get("qvar", False),
    )
    return DeviceInfo(
        **{k: v for k, v in d.items() if k not in ("imu", "touch", "capabilities")},
        imu=SensorInfo(**d["imu"]),
        touch=SensorInfo(**d["touch"]),
        capabilities=caps,
    )


def status_from_dict(d):
    return DeviceStatus(
        Battery(**d["battery"]),
        timedelta(seconds=d["uptime"]),
        d["streaming"],
        ImuConfig(**d["imu_config"]),
        StreamProfile(d["profile"]),
        LinkParams(**d["link"]),
        PowerState(**d.get("power", {})),
        d.get("drops", 0),
        TouchConfig(**d["touch_config"]) if d.get("touch_config") else None,
        d.get("boot_id"),
        codec.diagnostics_from_dict(d.get("diagnostics")),
    )


def is_jsonl(path):
    """Tell a JSONL recording from a binary one by its first bytes.

    A binary recording starts with a little-endian frame length, whose first
    byte can happen to be ``{``; four bytes of JSON text, however, never form a
    length within the frame size limit.
    """
    with open(path, "rb") as file:
        head = file.read(4)
    return head[:1] == b"{" and (len(head) < 4 or int.from_bytes(head, "little") > MAX_FRAME)


def read_rows(path):
    """Yield raw JSON rows, or binary records as dictionaries."""
    if is_jsonl(path):
        with open(path, encoding="utf8") as file:
            for line in file:
                if line.strip():
                    yield json.loads(line)
    else:
        for record in read_binary(path):
            kind = record.WhichOneof("payload")
            if kind == "external_json":
                data = json.loads(record.external_json)
                yield (
                    {"hdr": data}
                    if record.ch == "hdr"
                    else {"ch": record.ch, "t_host": record.t_host, **data}
                )
            elif kind:
                yield {
                    "ch": record.ch,
                    "t_host": record.t_host,
                    "sample_t_host": list(record.sample_t_host),
                    "t_arrival_mono": record.t_arrival_mono
                    if record.HasField("t_arrival_mono")
                    else None,
                    "t_arrival_host": record.t_arrival_host
                    if record.HasField("t_arrival_host")
                    else None,
                    "calibration_id": record.calibration_id,
                    "protobuf": getattr(record, kind).SerializeToString(),
                }


def read_frames(path):
    """Yield the header row, then ``(channel, value, t_host)`` in file order.

    IMU rows of a JSONL file are regrouped into their batches; binary frames
    are decoded with the IMU configuration in effect when they were recorded
    and with the capabilities in the header.
    """
    current = []
    metadata = {}
    config = ImuConfig()
    clock = DeviceClock()
    qvar = False

    def batch():
        first = current[0]
        return ImuBatch(
            first.t_dev_us,
            first.t_host,
            metadata.get("seq", 0),
            metadata.get("odr_hz", 240),
            metadata.get("boundary", False),
            tuple(current),
            **timing(metadata),
        )

    for row in read_rows(path):
        if "hdr" in row:
            if "status" in row["hdr"]:
                config = status_from_dict(row["hdr"]["status"]).imu_config
            qvar = bool(row["hdr"].get("info", {}).get("capabilities", {}).get("qvar", False))
            yield row
            continue
        ch = row["ch"]
        if "protobuf" in row:
            value = row["protobuf"]
            if ch == "imu":
                value = codec.imu(
                    value,
                    config,
                    clock,
                    row["t_host"],
                    recorded_t_host=row["t_host"],
                    qvar=qvar,
                )
                if value is None:
                    continue  # Delayed frame from a boot that had already ended.
                hosts = row.get("sample_t_host", [])
                if hosts:
                    if len(hosts) != len(value.samples):
                        raise ValueError("Recording sample timestamp count mismatch")
                    value = replace(
                        value,
                        samples=tuple(replace(s, t_host=h) for s, h in zip(value.samples, hosts)),
                    )
                meta = timing(row, boot_id=value.boot_id)
                value = replace(
                    value, **meta, samples=tuple(replace(s, **meta) for s in value.samples)
                )
            elif ch == "touch":
                value = codec.touch(value, clock, row["t_host"], recorded_t_host=row["t_host"])
                if value is None:
                    continue
                value = replace(value, **timing(row, boot_id=value.boot_id))
            elif ch == "status":
                value = codec.status(value)
                config = value.imu_config
            yield ch, value, row["t_host"]
            continue
        if ch == "imu":
            if "seq" in row and current:
                value = batch()
                yield "imu", value, value.t_host
                current = []
            if not current:
                metadata = row
            current.append(sample_from_row(row))
            continue
        # A status/touch row may interleave between complete batches, never
        # inside one writer operation; flush without losing the batch metadata.
        if current:
            value = batch()
            yield "imu", value, value.t_host
            current = []
        if ch == "touch":
            value = touch_from_row(row)
        elif ch == "status":
            value = status_from_dict(row)
            config = value.imu_config
        else:
            value = row
        yield ch, value, row.get("t_host", 0)
    if current:
        value = batch()
        yield "imu", value, value.t_host
