"""Decode raw notification payloads to canonical JSON lines.

Used to check that every SDK decodes the wire format identically:

    synosdk dump --accel-fs 4 --gyro-fs 2000 < frames.txt

``python -m synosdk.tools.dump`` is the same tool without the console script.

Input, one frame per line: ``<channel> <hex>`` where channel is ``imu`` or
``touch`` and hex is one notification payload (no hex at all is an empty
payload). Blank lines and lines starting with ``#`` are skipped.

Output, one JSON object per line, keys in this order, no spaces:

    {"ch":"imu","seq":N,"i":k,"t_dev_us":T,"a":[ax,ay,az],"g":[gx,gy,gz],"q":[w,x,y,z],"qvar_mv":V}
    {"ch":"touch","t_dev_us":T,"active":true,"position":0.500000,"sensors":[..]}

An IMU frame gives one line per sample (``i`` is the index in the batch);
``a`` is in g, ``g`` in degrees/s, ``q`` is null without orientation,
``qvar_mv`` is the Qvar count over 78 (0 when the sample carries none), and
``position`` is null when not touched. Floats have exactly 6 decimals.

A line that cannot be decoded is reported on stderr and skipped; the exit
status is then 1 (0 when every line decoded).
"""

import argparse
import string
import sys

from .. import codec
from .._proto import synoring_pb2 as pb


def _floats(values):
    return "[" + ",".join(f"{v:.6f}" for v in values) + "]"


def dump_frame(channel, payload, accel_fs_g=4, gyro_fs_dps=2000):
    """Return the output lines for one raw notification payload."""
    if channel == "imu":
        p = pb.ImuBatch.FromString(payload)
        return [
            f'{{"ch":"imu","seq":{p.seq},"i":{i},"t_dev_us":{t},'
            f'"a":{_floats(accel)},"g":{_floats(gyro)},'
            f'"q":{"null" if q is None else _floats(q)},"qvar_mv":{qvar_mv:.6f}}}'
            for i, (t, accel, gyro, q, qvar_mv) in enumerate(
                codec.imu_samples(p, accel_fs_g, gyro_fs_dps)
            )
        ]
    if channel == "touch":
        p = pb.TouchFrame.FromString(payload)
        position = codec.touch_position(p)
        return [
            f'{{"ch":"touch","t_dev_us":{p.t_dev_us},'
            f'"active":{"true" if p.active else "false"},'
            f'"position":{"null" if position is None else f"{position:.6f}"},'
            f'"sensors":[{",".join(str(v) for v in p.sensors)}]}}'
        ]
    raise ValueError(f"unknown channel {channel!r} (expected imu or touch)")


def dump_line(line, accel_fs_g=4, gyro_fs_dps=2000):
    """Return the output lines for one input line (empty for blanks and comments)."""
    line = line.strip()
    if not line or line.startswith("#"):
        return []
    channel, *rest = line.split(None, 1)
    digits = rest[0] if rest else ""
    if len(digits) % 2 or any(c not in string.hexdigits for c in digits):
        raise ValueError("payload is not an even number of hex digits")
    return dump_frame(channel, bytes.fromhex(digits), accel_fs_g, gyro_fs_dps)


DESCRIPTION = "Decode '<channel> <hex>' lines from stdin to canonical JSON lines."


def add_arguments(parser):
    """Add the tool's options to an argparse parser (also used by ``synosdk dump``)."""
    parser.add_argument(
        "--accel-fs",
        type=int,
        default=4,
        choices=sorted(codec.ACCEL_SCALE_G),
        help="accelerometer full scale in g (default: 4)",
    )
    parser.add_argument(
        "--gyro-fs",
        type=int,
        default=2000,
        choices=sorted(codec.GYRO_SCALE_DPS),
        help="gyroscope full scale in degrees/s (default: 2000)",
    )


def run(args, stdin=None, stdout=None):
    """Decode stdin to stdout with parsed options; returns the exit status."""
    stdin = sys.stdin if stdin is None else stdin
    stdout = sys.stdout if stdout is None else stdout
    failed = False
    for number, line in enumerate(stdin, 1):
        try:
            rows = dump_line(line, args.accel_fs, args.gyro_fs)
        except Exception as exc:
            print(f"line {number}: {exc}", file=sys.stderr)
            failed = True
            continue
        for row in rows:
            stdout.write(row + "\n")
    return 1 if failed else 0


def main(argv=None, stdin=None, stdout=None):
    parser = argparse.ArgumentParser(prog="python -m synosdk.tools.dump", description=DESCRIPTION)
    add_arguments(parser)
    return run(parser.parse_args(argv), stdin, stdout)


if __name__ == "__main__":
    sys.exit(main())
