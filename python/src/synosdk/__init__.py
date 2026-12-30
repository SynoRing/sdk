"""synosdk: Python SDK for the SynoRing smart ring (IMU + touch strip over BLE).

    import synosdk

    with synosdk.Ring.connect() as ring:
        print(ring.info.serial, ring.status().battery)
        with ring.stream_imu(orientation=True) as imu:
            for sample in imu:
                print(sample.accel_g, sample.gyro_dps, sample.orientation)

This top-level API is blocking. ``synosdk.aio`` is the same API for asyncio
(and what the blocking API runs on a background thread). Diagnostics live in
``synosdk.diagnostics`` and are unstable.
"""

from ._blocking import DEFAULT_TIMEOUT, CallbackHandle, Feed, Hub, ImuStream, Recorder, Ring, scan
from ._version import __version__
from .errors import (
    OtaError,
    ProtocolMismatch,
    RingBusy,
    RingCommandError,
    RingDisconnected,
    RingError,
    RingIdentityChanged,
    RingNotFound,
    RingTimeoutError,
    Unsupported,
)
from .orientation import Quaternion, Tare
from .protocol import (
    MAX_PROTO_VERSION,
    MIN_PROTO_VERSION,
    PROTOCOL_VERSION,
    SERVICE_UUID,
    format_protocol_version,
)
from .transport import ReplayTransport
from .transport.hub import HubTransport
from .types import (
    Battery,
    Capabilities,
    ClockSync,
    Connected,
    CustomProfile,
    DeviceInfo,
    DeviceStatus,
    Disconnected,
    ImageSlot,
    ImuBatch,
    ImuConfig,
    ImuSample,
    LinkParams,
    PowerPolicy,
    PowerState,
    Reconnecting,
    ReconnectPolicy,
    RingAdvertisement,
    StreamProfile,
    StreamStats,
    TouchConfig,
    TouchEvent,
    TouchFrame,
)

__all__ = [
    "DEFAULT_TIMEOUT",
    "MAX_PROTO_VERSION",
    "MIN_PROTO_VERSION",
    "PROTOCOL_VERSION",
    "SERVICE_UUID",
    "Battery",
    "CallbackHandle",
    "Capabilities",
    "ClockSync",
    "Connected",
    "CustomProfile",
    "DeviceInfo",
    "DeviceStatus",
    "Disconnected",
    "Feed",
    "Hub",
    "HubTransport",
    "ImageSlot",
    "ImuBatch",
    "ImuConfig",
    "ImuSample",
    "ImuStream",
    "LinkParams",
    "OtaError",
    "PowerPolicy",
    "PowerState",
    "ProtocolMismatch",
    "Quaternion",
    "ReconnectPolicy",
    "Reconnecting",
    "Recorder",
    "ReplayTransport",
    "Ring",
    "RingAdvertisement",
    "RingBusy",
    "RingCommandError",
    "RingDisconnected",
    "RingError",
    "RingIdentityChanged",
    "RingNotFound",
    "RingTimeoutError",
    "StreamProfile",
    "StreamStats",
    "Tare",
    "TouchConfig",
    "TouchEvent",
    "TouchFrame",
    "Unsupported",
    "__version__",
    "format_protocol_version",
    "scan",
]
