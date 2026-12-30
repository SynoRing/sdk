"""Stream two rings at once and print both, ten times a second.

    python dual_rings.py                     # the first two rings found
    python dual_rings.py SERIAL_A SERIAL_B   # two specific rings, by serial number

Each ring is one connection; both run on the SDK's background thread. The
loop below reads the newest sample of each with latest(), which never waits:
the usual shape of a control loop. Host timestamps (sample.t_host) of the two
rings are on the same clock, so the streams can be aligned.
"""

import sys
import time

import synosdk


def pick_two():
    """Return connect() selectors for two rings: serials from argv, else a scan."""
    if len(sys.argv) == 3:
        return [{"serial": sys.argv[1]}, {"serial": sys.argv[2]}]
    found = sorted(synosdk.scan(timeout=5), key=lambda adv: adv.rssi_dbm or -999, reverse=True)
    if len(found) < 2:
        raise SystemExit(f"Need two rings in range, found {len(found)}.")
    for adv in found[:2]:
        print(f"Using {adv.name or '(no name)'} at {adv.address}, RSSI {adv.rssi_dbm} dBm")
    return [{"address": adv.address} for adv in found[:2]]


def describe(label, sample):
    if sample is None:
        return f"{label}: waiting"
    gx, gy, gz = sample.gyro_dps
    text = f"{label}: gyro {gx:+7.1f} {gy:+7.1f} {gz:+7.1f}"
    if sample.orientation is not None:
        roll, pitch, yaw = sample.orientation.to_euler()
        text += f"  rpy {roll:+6.1f} {pitch:+6.1f} {yaw:+6.1f}"
    return text


def main():
    first, second = pick_two()
    with synosdk.Ring.connect(**first) as a, synosdk.Ring.connect(**second) as b:
        print(f"A = {a.info.serial}, B = {b.info.serial}")
        options = dict(profile="realtime", maxsize=0)  # latest() only: no queue needed
        with (
            a.stream_imu(orientation=a.info.capabilities.orientation, **options) as imu_a,
            b.stream_imu(orientation=b.info.capabilities.orientation, **options) as imu_b,
        ):
            while True:  # Ctrl-C to stop
                print(describe("A", imu_a.latest()), "|", describe("B", imu_b.latest()))
                time.sleep(0.1)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
