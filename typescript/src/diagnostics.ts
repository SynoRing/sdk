// Diagnostic tier: supply monitor, PMIC and boot evidence.
//
// Unstable. Everything in this module mirrors firmware internals and carries
// no compatibility promise: fields, names and meanings may change in any
// release, of the SDK or of the firmware. Use it to investigate a device, not
// as the foundation of a product feature.
//
// Access: `status.diagnostics` on any DeviceStatus. Device log lines arrive
// through the session's `log` event.

/**
 * Best-effort late low-supply warning. `supplyMv` is MCU VDD, NOT the cell.
 *
 * `low: null` means unavailable (no valid input this poll); `false` means no
 * warning was observed, not that the cell has ample charge. `warningSources`
 * is a latched mask: 1 = VDD droop, 2 = PMIC UVLO.
 */
export interface SupplyMonitor {
  low: boolean | null;
  supplyMv: number | null;
  pmicUvlo: boolean | null;
  warningSources: number;
}

/** Lossless wire enum; unknown numeric codes have no name. */
export interface DiagnosticEnum {
  code: number;
  name: string | null;
}

/** Validated previous-boot evidence, not proof of physical power loss. */
export interface PowerCheckpoint {
  /** Identity of the previous boot, 16 hex digits; null when zero. */
  bootId: string | null;
  checkpointSeq: number;
  /** On the previous boot's time axis. */
  tDevUs: number;
  kind: DiagnosticEnum;
  powerAction: DiagnosticEnum;
  actionOutcome: DiagnosticEnum;
  /** Negative errno when the action failed; zero is no recorded error, not evidence of success. */
  actionError: number;
  source: DiagnosticEnum;
}

/** Raw reset/latch evidence with explicit validity, including valid zero. */
export interface BootDiagnostics {
  resetreasRaw: number;
  resetreasValid: boolean;
  gpioLatchP0: number;
  gpioLatchP1: number;
  /** Bit 0 = P0, bit 1 = P1; an unsupported port is invalid, not a valid zero. */
  gpioLatchValidMask: number;
  captureStage: DiagnosticEnum;
  /** Null when the ring has no validated evidence of the previous boot. */
  previousCheckpoint: PowerCheckpoint | null;
}

/**
 * Cached PMIC evidence. Nothing here measures charge current.
 *
 * Receipt time and freshness belong to the host, outside this wire-shaped
 * model. Invalid raw input is retained, never padded or substituted from
 * older polls.
 */
export interface PowerDiagnostics {
  schemaVersion: number;
  sampleSeq: number;
  tDevUs: number;
  /** Null when the ring omitted the registers. */
  rawRegisters: Uint8Array | null;
  registerValidMask: number;
  ioError: number;
  ioErrorCount: number;
  flagsSinceBoot: number;
  historyComplete: boolean;
  inputState: DiagnosticEnum;
  chargeState: DiagnosticEnum;
  reasonMask: number;
  transitionSeq: number;
  boot: BootDiagnostics | null;
  tDevEndUs: number;
  rawPresence: DiagnosticEnum;
}

/**
 * Diagnostic part of a DeviceStatus.
 *
 * `power` is null when the device did not attach power diagnostics to this
 * status; that is not evidence of "no faults".
 */
export interface Diagnostics {
  supply: SupplyMonitor;
  power: PowerDiagnostics | null;
}

const RAW_OMITTED = 1;
const RAW_FULL = 2;
const REGISTER_COUNT = 11;

/** Contract violations of a PowerDiagnostics value; empty when it is well formed. */
export function powerContractErrors(d: PowerDiagnostics): string[] {
  const errors: string[] = [];
  if (d.schemaVersion !== 1) errors.push('unsupported_schema_version');
  if (d.rawPresence.code === RAW_FULL) {
    if (d.rawRegisters === null || d.rawRegisters.length !== REGISTER_COUNT) errors.push('full_raw_length');
  } else if (d.rawPresence.code === RAW_OMITTED) {
    if (d.rawRegisters && d.rawRegisters.length) errors.push('omitted_raw_nonempty');
  } else {
    errors.push('unknown_raw_presence');
  }
  return errors;
}

/**
 * One raw PMIC register by slot (0..10), or null unless the slot is valid:
 * zero remains distinct from unknown.
 */
export function powerRegister(d: PowerDiagnostics, index: number): number | null {
  if (!Number.isInteger(index) || index < 0 || index >= REGISTER_COUNT) {
    throw new RangeError(`Register slot ${index} is outside 0..${REGISTER_COUNT - 1}`);
  }
  if (
    d.schemaVersion === 1 &&
    d.rawPresence.code === RAW_FULL &&
    d.rawRegisters !== null &&
    d.rawRegisters.length === REGISTER_COUNT &&
    d.registerValidMask & (1 << index)
  ) {
    return d.rawRegisters[index] ?? null;
  }
  return null;
}
