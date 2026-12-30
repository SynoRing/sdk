"""Exceptions raised by the SDK. All derive from :class:`RingError`."""


class RingError(Exception):
    """Base class of every SDK error."""


class RingNotFound(RingError):
    """No advertising ring matched the request."""


class RingDisconnected(RingError):
    """The connection was lost or closed. In-flight commands are not retried."""


class RingIdentityChanged(RingError):
    """The device found on reconnect has another serial number."""


class ProtocolMismatch(RingError):
    """The ring speaks a protocol version outside the range this SDK supports.

    ``upgrade`` names the side that is behind: ``"firmware"`` or ``"sdk"``.
    ``device`` is the ring's version and ``supported`` the accepted range,
    both as dotted text (``"0.2.0"``, ``"0.1.x"``); ``device_wire`` and
    ``supported_wire`` are the same as the numbers used on the wire
    (``200``, ``(100, 199)``).
    """

    def __init__(self, device, supported):
        from .protocol import format_protocol_range, format_protocol_version

        low, high = supported
        self.device_wire = int(device)
        self.supported_wire = (int(low), int(high))
        self.device = format_protocol_version(device)
        self.supported = format_protocol_range(low, high)
        self.upgrade = "firmware" if self.device_wire < low else "sdk"
        advice = "update the firmware" if self.upgrade == "firmware" else "update the SDK"
        super().__init__(
            f"Protocol mismatch: ring speaks protocol {self.device}, "
            f"this SDK supports {self.supported}: {advice}."
        )


class Unsupported(RingError):
    """The connected device or transport does not provide the requested feature."""


class RingTimeoutError(RingError):
    """A device response or a blocking call timed out."""


class RingCommandError(RingError):
    """The device rejected a command."""

    def __init__(self, status, detail):
        self.status, self.detail = status, detail
        super().__init__(f"Device rejected command ({status}): {detail}")


class RingBusy(RingError):
    """Conflicting stream ownership or Hub configuration."""


class OtaError(RingError):
    """Firmware update failure, annotated with the stage that failed."""

    def __init__(self, stage, detail):
        self.stage = stage
        super().__init__(f"OTA {stage}: {detail}")
