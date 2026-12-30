"""The only boundary between protobuf messages and the public data models."""

from dataclasses import fields
from datetime import timedelta
from enum import Enum

from ._proto import synoring_pb2 as pb
from .diagnostics import (
    BootDiagnostics,
    DiagnosticEnum,
    Diagnostics,
    LogMessage,
    PowerCheckpoint,
    PowerDiagnostics,
    SupplyMonitor,
)
from .orientation import decode_orientation
from .types import (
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

#: Physical value of one raw count, by configured full scale.
ACCEL_SCALE_G = {2: 0.000061, 4: 0.000122, 8: 0.000244, 16: 0.000488}
GYRO_SCALE_DPS = {250: 0.00875, 500: 0.0175, 1000: 0.035, 2000: 0.07}
#: Raw counts of ``ImuSample.qvar`` per millivolt at the electrode (typical).
QVAR_LSB_PER_MV = 78


def boot_id(value):
    """Wire boot identity as the 16-digit hex string used by the models."""
    return f"{value:016x}"


def info(data, address="", dis=None):
    p = pb.DeviceInfo.FromString(data)
    dis = dis or {}

    def sensor(s):
        return SensorInfo(s.model, s.id, s.present, s.electrodes)

    c = p.caps
    return DeviceInfo(
        p.serial,
        p.model,
        dis.get("manufacturer", "SynoRing"),
        p.hw_revision,
        p.fw_version,
        p.proto_version,
        address,
        p.name,
        sensor(p.imu),
        sensor(p.touch),
        Capabilities(
            tuple(c.odr_hz),
            tuple(c.accel_fs_g),
            tuple(c.gyro_fs_dps),
            (c.batch_min, c.batch_max),
            tuple(StreamProfile(v) for v in c.profiles),
            c.ota,
            PowerCapabilities(c.hard_reset_on_battery, c.ship_on_battery),
            c.orientation,
            c.orientation_max_hz,
            c.qvar,
        ),
        boot_id(p.boot_id),
    )


def status(data):
    p = pb.DeviceStatus.FromString(data)
    m = p.supply_monitor
    low = m.low if (m.low or m.supply_valid or m.pmic_valid) else None
    return DeviceStatus(
        # On the wire 0 means "no estimate"; an empty cell reports 1.
        Battery(p.battery_pct or None, p.charging, p.vin_present, p.charge_done),
        timedelta(milliseconds=p.uptime_ms),
        p.streaming,
        ImuConfig(p.odr_hz, p.accel_fs_g, p.gyro_fs_dps, p.batch_size, p.orientation),
        StreamProfile(p.profile),
        LinkParams(p.conn_interval_us / 1000, p.conn_latency, p.phy),
        PowerState(
            "ACTIVE",
            pb.WakeReason.Name(p.power.wake_reason).removeprefix("WAKE_"),
            pb.PowerAction.Name(p.power.last_off_reason).removeprefix("POWER_")
            if p.power.has_last_off
            else None,
        ),
        p.drops,
        TouchConfig(
            p.touch_config.enter_threshold,
            p.touch_config.hold_threshold,
            p.touch_config.noise_floor,
            p.touch_config.release_ms,
            p.touch_config.sensitivity,
            tuple(p.touch_config.electrode_sensitivity_offset),
            tuple(p.touch_config.electrode_gain_pct),
        )
        if p.HasField("touch_config")
        else None,
        boot_id(p.boot_id),
        Diagnostics(
            SupplyMonitor(
                low,
                m.supply_mv if m.supply_valid else None,
                m.pmic_uvlo if m.pmic_valid else None,
                m.warning_sources,
            ),
            _diagnostic_model(p.power_diagnostics) if p.HasField("power_diagnostics") else None,
        ),
    )


def sample_period_us(p):
    """Sample spacing of a batch in device microseconds (may be fractional).

    ``sample_period_us`` when the batch carries it, otherwise ``1e6 / odr_hz``.
    """
    if p.sample_period_us:
        return p.sample_period_us
    if not p.odr_hz:
        raise ValueError("ImuBatch carries neither sample_period_us nor odr_hz")
    return 1e6 / p.odr_hz


def _scale(table, full_scale, what):
    try:
        return table[full_scale]
    except KeyError:
        raise ValueError(f"Unsupported {what} full scale: {full_scale}") from None


def imu_samples(p, accel_fs_g, gyro_fs_dps):
    """Clock-free decode of a parsed ``ImuBatch``.

    Returns one ``(t_dev_us, accel_g, gyro_dps, orientation, qvar_mv)`` per
    sample. Sample ``i`` is stamped ``t_dev_us + round(i * period)``, where
    ``period`` is ``sample_period_us`` or, when that is zero, ``1e6 / odr_hz``;
    ``round`` is round-half-to-even on the double-precision product.
    ``qvar_mv`` is ``qvar / 78`` whatever the ring's capabilities are; the
    caller decides whether the ring has a Qvar electrode.
    """
    accel_scale = _scale(ACCEL_SCALE_G, accel_fs_g, "accelerometer")
    gyro_scale = _scale(GYRO_SCALE_DPS, gyro_fs_dps, "gyroscope")
    period = sample_period_us(p)
    orientations = decode_orientation(p.orientation, len(p.samples))
    return [
        (
            p.t_dev_us + round(i * period),
            tuple(v * accel_scale for v in (s.ax, s.ay, s.az)),
            tuple(v * gyro_scale for v in (s.gx, s.gy, s.gz)),
            orientations[i],
            s.qvar / QVAR_LSB_PER_MV,
        )
        for i, s in enumerate(p.samples)
    ]


def imu(data, config, clock, arrival, force_boundary=False, recorded_t_host=None, qvar=False):
    """Decode an IMU notification; ``qvar`` is the ring's ``Capabilities.qvar``."""
    p = pb.ImuBatch.FromString(data)
    boundary = p.stream_boundary or force_boundary
    boot = boot_id(p.boot_id)
    if not clock.set_boot(boot):
        return None
    metadata = dict(
        boot_id=boot,
        calibration_id=clock.calibration.calibration_id if clock.calibration else 0,
        t_arrival_mono=arrival if recorded_t_host is None else None,
        t_arrival_host=arrival + clock.wall_delta if recorded_t_host is None else None,
    )
    period = sample_period_us(p)
    # Anchor passive synchronization to the newest sample; batching delay is known.
    clock.observe(p.t_dev_us + round((len(p.samples) - 1) * period), arrival)
    samples = []
    for t, accel, gyro, orientation, qvar_mv in imu_samples(
        p, config.accel_fs_g, config.gyro_fs_dps
    ):
        host = clock.map(t) if recorded_t_host is None else recorded_t_host + (t - p.t_dev_us) / 1e6
        samples.append(
            ImuSample(
                t,
                host,
                accel,
                gyro,
                orientation=orientation,
                qvar_mv=qvar_mv if qvar else None,
                **metadata,
            )
        )
    return ImuBatch(
        p.t_dev_us,
        samples[0].t_host if samples else clock.map(p.t_dev_us),
        p.seq,
        p.odr_hz,
        boundary,
        tuple(samples),
        **metadata,
    )


def touch_position(p):
    """Normalized 0..1 position of a parsed ``TouchFrame``, None when not touched."""
    return p.position / 1000 if p.active and p.position >= 0 else None


def touch(data, clock, arrival, recorded_t_host=None):
    p = pb.TouchFrame.FromString(data)
    boot = boot_id(p.boot_id)
    if not clock.set_boot(boot):
        return None
    clock.observe(p.t_dev_us, arrival)
    return TouchFrame(
        p.t_dev_us,
        clock.map(p.t_dev_us) if recorded_t_host is None else recorded_t_host,
        p.active,
        touch_position(p),
        tuple(p.sensors),
        boot_id=boot,
        calibration_id=clock.calibration.calibration_id if clock.calibration else 0,
        t_arrival_mono=arrival if recorded_t_host is None else None,
        t_arrival_host=arrival + clock.wall_delta if recorded_t_host is None else None,
    )


def event(data):
    p = pb.Event.FromString(data)
    kind = p.WhichOneof("event")
    value = getattr(p, kind) if kind else None
    if kind == "log":
        value = LogMessage(value.level, value.t_ms, value.text)
    return kind, value


def command(req_id, name, values=None):
    p = pb.Command(req_id=req_id)
    field = getattr(p, name)
    field.SetInParent()
    for key, value in (values or {}).items():
        if isinstance(value, dict):
            for k, v in value.items():
                setattr(getattr(field, key), k, v)
        elif isinstance(value, (list, tuple)):
            getattr(field, key).extend(value)
        else:
            setattr(field, key, value)
    return p.SerializeToString()


_DIAGNOSTIC_MODELS = {
    "PowerDiagnostics": PowerDiagnostics,
    "BootDiagnostics": BootDiagnostics,
    "PowerCheckpoint": PowerCheckpoint,
}


def _diagnostic_model(message):
    values = {}
    for descriptor in message.DESCRIPTOR.fields:
        name = descriptor.name
        value = getattr(message, name)
        if descriptor.message_type is not None:
            value = _diagnostic_model(value) if message.HasField(name) else None
        elif descriptor.enum_type is not None:
            known = descriptor.enum_type.values_by_number.get(value)
            value = DiagnosticEnum(value, known.name if known is not None else None)
        elif name == "raw_registers":
            # Preserve malformed FULL empty bytes as b"" and nonempty OMITTED
            # input losslessly, with contract_errors exposed separately.
            value = bytes(value) if value or message.raw_presence == 2 else None
        values[name] = value
    return _DIAGNOSTIC_MODELS[message.DESCRIPTOR.name](**values)


def power_diagnostics_from_dict(data):
    """Read the canonical JSON form, including absent fields and unknown enums."""
    if data is None:
        return None

    def message_from_dict(message, values):
        message.SetInParent()
        for descriptor in message.DESCRIPTOR.fields:
            name = descriptor.name
            value = values.get(name)
            if value is None:
                continue
            if descriptor.message_type is not None:
                message_from_dict(getattr(message, name), value)
            elif descriptor.enum_type is not None:
                setattr(message, name, int(value["code"]))
            elif name == "raw_registers":
                setattr(message, name, bytes(value))
            elif descriptor.type == descriptor.TYPE_UINT64:
                setattr(message, name, int(value))
            else:
                setattr(message, name, value)
        return message

    return _diagnostic_model(message_from_dict(pb.PowerDiagnostics(), data))


def diagnostics_from_dict(data):
    """Inverse of ``json_value(status.diagnostics)``."""
    if data is None:
        return None
    return Diagnostics(
        SupplyMonitor(**data.get("supply", {})),
        power_diagnostics_from_dict(data.get("power")),
    )


def json_value(value):
    """Serialize the public models to JSON-compatible values."""
    if hasattr(value, "__dataclass_fields__"):
        return {
            f.name: str(getattr(value, f.name))
            if f.metadata.get("uint64")
            else json_value(getattr(value, f.name))
            for f in fields(value)
        }
    if isinstance(value, dict):
        return {k: json_value(v) for k, v in value.items()}
    if isinstance(value, (tuple, list, set, bytes)):
        return [json_value(v) for v in value]
    if isinstance(value, timedelta):
        return value.total_seconds()
    if isinstance(value, Enum):
        return value.value
    return value


def replay_command(data, status):
    """Acknowledge playback controls; reject writes that would need hardware."""
    cmd = pb.Command.FromString(data)
    name = cmd.WhichOneof("cmd")
    replies = []
    error = name not in (
        "start_stream",
        "stop_stream",
        "set_imu_config",
        "set_stream_profile",
        "get_device_status",
    )
    if name == "set_stream_profile":
        replies.append(
            pb.Event(
                profile_applied=pb.ProfileApplied(
                    req_id=cmd.req_id,
                    profile=cmd.set_stream_profile.profile,
                    ci_actual=round(status.link.conn_interval_ms / 1.25),
                    latency_actual=status.link.latency,
                    phy_actual=status.link.phy,
                )
            ).SerializeToString()
        )
    replies.append(
        pb.Event(
            ack=pb.Ack(
                req_id=cmd.req_id,
                status=pb.ACK_ERR_UNSUPPORTED if error else 0,
                detail="Replay is read-only" if error else "",
            )
        ).SerializeToString()
    )
    return name, getattr(cmd, name), replies


def command_values(data):
    from google.protobuf.json_format import MessageToDict

    p = pb.Command.FromString(data)
    name = p.WhichOneof("cmd")
    return (
        p.req_id,
        name,
        MessageToDict(
            getattr(p, name),
            preserving_proto_field_name=True,
            use_integers_for_enums=True,
            always_print_fields_with_no_presence=True,
        ),
    )


def hub_replies(req_id, method, result):
    replies = []
    if method == "get_device_time":
        replies.append(
            pb.Event(time_reply=pb.TimeReply(req_id=req_id, t_dev_us=result["t_dev_us"]))
        )
    if method == "set_stream_profile":
        link = result["link"]
        replies.append(
            pb.Event(
                profile_applied=pb.ProfileApplied(
                    req_id=req_id,
                    profile=result["profile"],
                    ci_actual=round(link["conn_interval_ms"] / 1.25),
                    latency_actual=link["latency"],
                    phy_actual=link["phy"],
                )
            )
        )
    replies.append(pb.Event(ack=pb.Ack(req_id=req_id)))
    return [r.SerializeToString() for r in replies]
