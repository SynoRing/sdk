"""Protocol constants: GATT UUIDs and the supported protocol version range.

A protocol version is ``major.minor.patch``. On the wire
(``DeviceInfo.proto_version``) it is one number,
``major * 10000 + minor * 100 + patch``: 0.1.0 is ``100``. Additive changes
raise the patch number, so an SDK built for 0.1.z works with every 0.1.x ring.
"""

from ._proto._meta import PROTO_VERSION
from .errors import ProtocolMismatch


def format_protocol_version(value):
    """Format a wire protocol version as ``"major.minor.patch"`` (100 -> "0.1.0")."""
    value = int(value)
    return f"{value // 10000}.{value // 100 % 100}.{value % 100}"


def format_protocol_range(low, high):
    """Format an inclusive wire range for display: (100, 199) -> "0.1.x"."""
    low, high = int(low), int(high)
    if low % 100 == 0 and high == low + 99:
        return f"{low // 10000}.{low // 100 % 100}.x"
    if low == high:
        return format_protocol_version(low)
    return f"{format_protocol_version(low)} to {format_protocol_version(high)}"


#: The protocol version this SDK is built for, for display. The wire value
#: is :data:`PROTO_VERSION`.
PROTOCOL_VERSION = format_protocol_version(PROTO_VERSION)
#: Oldest and newest device protocol versions this SDK talks to, inclusive,
#: as wire values: every 0.1.x.
MIN_PROTO_VERSION = 100
MAX_PROTO_VERSION = 199

_BASE = "-5b2e-4c7d-9a6f-1e8c2d4b7a90"
#: Channel name to characteristic UUID; "service" is the advertised service.
UUIDS = {
    name: f"f3a100{n:02x}{_BASE}"
    for n, name in enumerate(("service", "imu", "status", "command", "event", "touch", "info"))
}
#: The only thing discovery matches on. The advertised name is display only.
SERVICE_UUID = UUIDS["service"]


def check_protocol_version(device_version):
    """Raise :class:`ProtocolMismatch` unless the device's wire version is supported."""
    if not MIN_PROTO_VERSION <= device_version <= MAX_PROTO_VERSION:
        raise ProtocolMismatch(device_version, (MIN_PROTO_VERSION, MAX_PROTO_VERSION))


__all__ = [
    "MAX_PROTO_VERSION",
    "MIN_PROTO_VERSION",
    "PROTOCOL_VERSION",
    "PROTO_VERSION",
    "SERVICE_UUID",
    "UUIDS",
    "check_protocol_version",
    "format_protocol_range",
    "format_protocol_version",
]
