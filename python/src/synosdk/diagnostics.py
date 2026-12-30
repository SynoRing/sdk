"""Diagnostic tier: supply monitor, PMIC and boot evidence, device logs.

**Unstable.** Everything in this module mirrors firmware internals and carries
no compatibility promise: fields, names and meanings may change in any release,
of the SDK or of the firmware. Use it to investigate a device, not as the
foundation of a product feature. Nothing here is exported from ``synosdk``.

Access:

* ``status.diagnostics`` (a :class:`Diagnostics`) on any ``DeviceStatus``;
* :func:`logs` for the device log stream.
"""

from dataclasses import dataclass, field


@dataclass(frozen=True)
class SupplyMonitor:
    """Best-effort late low-supply warning. ``supply_mv`` is MCU VDD, NOT the cell.

    ``low=None`` means unavailable (no valid input this poll); ``False`` means
    no warning was observed, not that the cell has ample charge.
    ``warning_sources`` is a latched mask: 1 = VDD droop, 2 = PMIC UVLO.
    """

    low: bool | None = None
    supply_mv: int | None = None
    pmic_uvlo: bool | None = None
    warning_sources: int = 0


@dataclass(frozen=True)
class DiagnosticEnum:
    """Lossless wire enum; unknown numeric codes have no name."""

    code: int = 0
    name: str | None = None


@dataclass(frozen=True)
class PowerCheckpoint:
    """Validated previous-boot evidence, not proof of physical power loss."""

    boot_id: int = field(default=0, metadata={"uint64": True})
    checkpoint_seq: int = 0
    t_dev_us: int = field(default=0, metadata={"uint64": True})
    kind: DiagnosticEnum = DiagnosticEnum(0, "POWER_CHECKPOINT_UNKNOWN")
    power_action: DiagnosticEnum = DiagnosticEnum(0, "DIAGNOSTIC_POWER_ACTION_UNKNOWN")
    action_outcome: DiagnosticEnum = DiagnosticEnum(0, "POWER_ACTION_OUTCOME_UNKNOWN")
    action_error: int = 0
    source: DiagnosticEnum = DiagnosticEnum(0, "POWER_CHECKPOINT_SOURCE_UNKNOWN")


@dataclass(frozen=True)
class BootDiagnostics:
    """Raw reset/latch evidence with explicit validity, including valid zero."""

    resetreas_raw: int = 0
    resetreas_valid: bool = False
    gpio_latch_p0: int = 0
    gpio_latch_p1: int = 0
    gpio_latch_valid_mask: int = 0
    capture_stage: DiagnosticEnum = DiagnosticEnum(0, "BOOT_CAPTURE_UNKNOWN")
    previous_checkpoint: PowerCheckpoint | None = None


@dataclass(frozen=True)
class PowerDiagnostics:
    """Cached PMIC evidence. Nothing here measures charge current.

    Receipt time and freshness belong to the host, outside this wire-shaped
    model. Invalid raw input is retained, never padded or substituted from
    older polls.
    """

    schema_version: int = 0
    sample_seq: int = 0
    t_dev_us: int = field(default=0, metadata={"uint64": True})
    raw_registers: bytes | None = None
    register_valid_mask: int = 0
    io_error: int = 0
    io_error_count: int = 0
    flags_since_boot: int = 0
    history_complete: bool = False
    input_state: DiagnosticEnum = DiagnosticEnum(0, "POWER_INPUT_UNKNOWN")
    charge_state: DiagnosticEnum = DiagnosticEnum(0, "POWER_CHARGE_UNKNOWN")
    reason_mask: int = 0
    transition_seq: int = 0
    boot: BootDiagnostics | None = None
    t_dev_end_us: int = field(default=0, metadata={"uint64": True})
    raw_presence: DiagnosticEnum = DiagnosticEnum(0, "POWER_RAW_UNKNOWN")

    @property
    def contract_errors(self) -> tuple[str, ...]:
        """Out-of-band contract violations; never part of the JSON object."""
        errors = []
        if self.schema_version != 1:
            errors.append("unsupported_schema_version")
        if self.raw_presence.code == 2:
            if self.raw_registers is None or len(self.raw_registers) != 11:
                errors.append("full_raw_length")
        elif self.raw_presence.code == 1:
            if self.raw_registers:
                errors.append("omitted_raw_nonempty")
        else:
            errors.append("unknown_raw_presence")
        return tuple(errors)

    def register(self, index: int) -> int | None:
        """Return only a valid v1 FULL slot; zero remains distinct from unknown."""
        if not 0 <= index < 11:
            raise IndexError(index)
        if (
            self.schema_version == 1
            and self.raw_presence.code == 2
            and self.raw_registers is not None
            and len(self.raw_registers) == 11
            and self.register_valid_mask & (1 << index)
        ):
            return self.raw_registers[index]
        return None


@dataclass(frozen=True)
class Diagnostics:
    """Diagnostic part of a ``DeviceStatus``.

    ``power`` is None when the device did not attach power diagnostics to this
    status; that is not evidence of "no faults".
    """

    supply: SupplyMonitor = field(default_factory=SupplyMonitor)
    power: PowerDiagnostics | None = None


@dataclass(frozen=True)
class LogMessage:
    """One device log line. ``level``: 0 debug, 1 info, 2 warning, 3 error."""

    level: int
    t_ms: int
    text: str


def logs(ring):
    """Iterate device log lines as :class:`LogMessage`.

    Works with both APIs: ``async for`` on a ``synosdk.aio.Ring``, plain
    ``for`` on a blocking ``synosdk.Ring``. Device logs are also forwarded to
    the Python logger ``synosdk.device`` whether or not this is used.
    """
    return ring._logs()


__all__ = [
    "BootDiagnostics",
    "DiagnosticEnum",
    "Diagnostics",
    "LogMessage",
    "PowerCheckpoint",
    "PowerDiagnostics",
    "SupplyMonitor",
    "logs",
]
