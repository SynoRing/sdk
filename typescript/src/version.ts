// Protocol version numbers as text.
//
// A protocol version is major.minor.patch. On the wire
// (DeviceInfo.proto_version) it is one number,
// major * 10000 + minor * 100 + patch: 0.1.0 is 100.

/** Format a wire protocol version as "major.minor.patch" (100 -> "0.1.0"). */
export function formatProtocolVersion(value: number): string {
  const v = Math.trunc(value);
  return `${Math.floor(v / 10000)}.${Math.floor(v / 100) % 100}.${v % 100}`;
}

/** Format an inclusive wire range for display: (100, 199) -> "0.1.x". */
export function formatProtocolRange(low: number, high: number): string {
  if (low % 100 === 0 && high === low + 99) return `${Math.floor(low / 10000)}.${Math.floor(low / 100) % 100}.x`;
  if (low === high) return formatProtocolVersion(low);
  return `${formatProtocolVersion(low)} to ${formatProtocolVersion(high)}`;
}
