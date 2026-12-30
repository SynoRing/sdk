"""Immutable data models in physical units."""

from dataclasses import dataclass, field
from datetime import timedelta
from enum import IntEnum

from .orientation import Quaternion
from .protocol import format_protocol_version


class StreamProfile(IntEnum):
    """Firmware stream modes."""

    IDLE = 0
    REALTIME = 1
    RECORD = 2
    TRANSFER = 3
    CUSTOM = 4


@dataclass(frozen=True)
class ImuConfig:
    """Requested sensor settings.

    ``orientation`` turns on the on-device orientation output; it needs
    ``info.capabilities.orientation``.
    """

    odr_hz: int = 240
    accel_fs_g: int = 4
    gyro_fs_dps: int = 2000
    batch_size: int = 2
    orientation: bool = False


@dataclass(frozen=True)
class CustomProfile:
    """Custom link profile. Connection intervals use 1.25 ms units."""

    batch_size: int = 2
    ci_min: int = 6
    ci_max: int = 12
    latency: int = 0
    phy: int = 2
    on_tx_full: int = 0
    buffer_ms: int = 0
    # Motion gate in dps, 0..100 (0 = off). While the gyro rests, the firmware
    # sends one averaged sample every 0.25 s instead of every batch.
    motion_gate_dps: int = 0


@dataclass(frozen=True)
class SensorInfo:
    """Detected sensor identity."""

    model: str = ""
    id: int = 0
    present: bool = False
    electrodes: int = 0


@dataclass(frozen=True)
class PowerCapabilities:
    """Power actions available at run time."""

    hard_reset_on_battery: bool = False
    ship_on_battery: bool = False


@dataclass(frozen=True)
class Capabilities:
    """Settings the firmware supports.

    With orientation enabled its output rate equals the ODR up to
    ``orientation_max_hz``; above that, values update at ``orientation_max_hz``
    and repeat between updates. ``qvar`` says that a Qvar electrode is wired:
    only then do samples carry ``ImuSample.qvar_mv``.
    """

    odr_hz: tuple[int, ...] = ()
    accel_fs_g: tuple[int, ...] = ()
    gyro_fs_dps: tuple[int, ...] = ()
    batch_size: tuple[int, int] = (1, 12)
    profiles: tuple[StreamProfile, ...] = ()
    ota: bool = False
    power: PowerCapabilities = field(default_factory=PowerCapabilities)
    orientation: bool = False
    orientation_max_hz: int = 0
    qvar: bool = False


@dataclass(frozen=True)
class DeviceInfo:
    """Static identity, read once per connection.

    ``name`` is the advertised name: for display only, never used to find or
    select a ring. ``boot_id`` changes on every device boot. ``proto_version``
    is the protocol version as sent on the wire (101 for 0.1.1); ``protocol``
    is the same as text.
    """

    serial: str
    model: str
    manufacturer: str
    hw_revision: str
    fw_version: str
    proto_version: int
    ble_address: str
    name: str
    imu: SensorInfo
    touch: SensorInfo
    capabilities: Capabilities
    boot_id: str | None = None

    @property
    def protocol(self):
        """The ring's protocol version as ``"major.minor.patch"``."""
        return format_protocol_version(self.proto_version)


@dataclass(frozen=True)
class Battery:
    """Battery and charger state. ``percent`` is None while no estimate exists."""

    percent: int | None = None
    charging: bool = False
    vin_present: bool = False
    charge_done: bool = False


@dataclass(frozen=True)
class LinkParams:
    """Negotiated link values."""

    conn_interval_ms: float = 0
    latency: int = 0
    phy: int = 0


@dataclass(frozen=True)
class PowerState:
    """Boot reason and previous power action."""

    state: str = "ACTIVE"
    wake_reason: str = "POWER_ON"
    last_off_reason: str | None = None


@dataclass(frozen=True)
class PowerPolicy:
    """Persistent idle and wake policy."""

    idle_timeout_s: int = 600
    wake_on_touch: bool = True
    wake_on_motion: bool = True
    low_battery_standby: bool = True


@dataclass(frozen=True)
class TouchConfig:
    """Touch tuning, stored on the device across reboots.

    sensitivity: 0=0.1, 1=0.2, 2=0.3, 3=0.4 pF per 50 counts; 3 is the lowest
    gain. Changing sensitivity recalibrates the touch controller: release the
    electrodes first. Threshold-only updates do not recalibrate.

    Per-electrode tuning (protocol 0.1.1 and later): six values each, in the
    order of ``TouchFrame.sensors`` (physical left to right).

    electrode_sensitivity_offset: added to ``sensitivity`` to give that
    electrode's setting in the touch controller; every sum must stay within
    0..3. Changing an effective value recalibrates the controller like a
    ``sensitivity`` change.

    electrode_gain_pct: 25..400, 100 = unchanged. The ring scales that
    electrode's count by it before the thresholds, the noise floor and the
    position are evaluated; ``TouchFrame.sensors`` stay unscaled.

    In a request an empty tuple keeps the ring's current values. A config read
    from the ring carries both tuples, or two empty ones when the ring has no
    per-electrode tuning. Lists are accepted and stored as tuples.
    """

    enter_threshold: int = 180
    hold_threshold: int = 140
    noise_floor: int = 50
    release_ms: int = 40
    sensitivity: int = 3
    electrode_sensitivity_offset: tuple[int, ...] = ()
    electrode_gain_pct: tuple[int, ...] = ()

    def __post_init__(self):
        # JSON (Hub, recordings) delivers lists; compare and hash as tuples.
        for name in ("electrode_sensitivity_offset", "electrode_gain_pct"):
            object.__setattr__(self, name, tuple(getattr(self, name)))


@dataclass(frozen=True)
class DeviceStatus:
    """Dynamic device state.

    ``diagnostics`` is a :class:`synosdk.diagnostics.Diagnostics`; it belongs
    to the unstable diagnostic tier.
    """

    battery: Battery
    uptime: timedelta
    streaming: bool
    imu_config: ImuConfig
    profile: StreamProfile
    link: LinkParams
    power: PowerState = field(default_factory=PowerState)
    drops: int = 0
    touch_config: TouchConfig | None = None
    boot_id: str | None = None
    diagnostics: object | None = None


@dataclass(frozen=True)
class ImuSample:
    """Acceleration in g, rotation rate in degrees/s, optional orientation.

    ``orientation`` is None unless the stream was started with orientation
    enabled. After ``stream.zero()`` it is relative to the stored reference.

    ``qvar_mv`` is the potential at the Qvar electrode in millivolts,
    unfiltered, converted with the sensor's typical 78 counts per mV. It is
    None unless ``info.capabilities.qvar``. The ring carries Qvar at IMU rates
    up to 240 Hz; at 480 and 960 Hz the value is 0.
    """

    t_dev_us: int
    t_host: float
    accel_g: tuple[float, float, float]
    gyro_dps: tuple[float, float, float]
    boot_id: str | None = None
    calibration_id: int = 0
    t_arrival_mono: float | None = None
    t_arrival_host: float | None = None
    orientation: Quaternion | None = None
    qvar_mv: float | None = None


@dataclass(frozen=True)
class ImuBatch:
    """One notification: a sequenced batch of samples."""

    t_dev_us: int
    t_host: float
    seq: int
    odr_hz: int
    stream_boundary: bool
    samples: tuple[ImuSample, ...]
    boot_id: str | None = None
    calibration_id: int = 0
    t_arrival_mono: float | None = None
    t_arrival_host: float | None = None


@dataclass(frozen=True)
class TouchFrame:
    """Normalized position (0..1, None when not touched) and raw electrode counts."""

    t_dev_us: int
    t_host: float
    active: bool
    position: float | None
    sensors: tuple[int, ...]
    boot_id: str | None = None
    calibration_id: int = 0
    t_arrival_mono: float | None = None
    t_arrival_host: float | None = None


@dataclass(frozen=True)
class RingAdvertisement:
    """A ring seen while scanning. ``name`` is for display only."""

    name: str
    address: str
    rssi_dbm: int | None


@dataclass(frozen=True)
class ReconnectPolicy:
    """Exponential reconnect delays. Pass ``reconnect=None`` to disable."""

    initial_backoff_s: float = 0.5
    max_backoff_s: float = 10
    max_attempts: int | None = None


@dataclass(frozen=True)
class Connected:
    """A connection is ready."""

    serial: str


@dataclass(frozen=True)
class Disconnected:
    """The link closed, with the reason."""

    reason: str


@dataclass(frozen=True)
class Reconnecting:
    """A reconnect attempt is starting."""

    attempt: int


@dataclass(frozen=True)
class ClockSync:
    """Calibration estimate; uncertainty is not a measured accuracy guarantee.

    offset_us keeps device-minus-host monotonic midpoint semantics.
    host_monotonic = slope * device_seconds + intercept_s.
    t_host adds wall_delta_s, fixed at session creation to survive wall-clock steps.
    """

    offset_us: float
    rtt_us: float
    method: str = "four_timestamp"
    boot_id: str | None = None
    calibration_id: int = 0
    slope: float = 1.0
    intercept_s: float = 0.0
    wall_delta_s: float = 0.0
    calibrated_mono: float = 0.0
    uncertainty_us: float = 0.0
    drift_ppm: float | None = None
    probes: tuple[dict, ...] = ()


@dataclass(frozen=True)
class Percentiles:
    """Latency percentiles in milliseconds."""

    p50: float = 0
    p90: float = 0
    p99: float = 0


@dataclass(frozen=True)
class StreamStats:
    """Loss and timing statistics of one IMU stream.

    ``drops`` counts batches lost before they reached the host;
    ``queue_overflow`` counts batches the host discarded because the consumer
    was too slow.
    """

    rate_hz: float = 0
    drops: int = 0
    queue_overflow: int = 0
    boundaries: int = 0
    latency_ms: Percentiles = field(default_factory=Percentiles)


@dataclass(frozen=True)
class TouchEvent:
    """A recognized gesture: ``tap``, ``double_tap`` or ``swipe``."""

    kind: str
    t_host: float
    position: float | None
    displacement: float = 0


@dataclass(frozen=True)
class ImageSlot:
    """One MCUboot image slot."""

    slot: int
    version: str
    hash: str
    confirmed: bool
    pending: bool
    active: bool
