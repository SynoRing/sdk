"""Print live IMU samples from the first ring in range.

    pip install synosdk
    python print_imu.py

Stop with Ctrl-C.
"""

import synosdk


def main():
    with synosdk.Ring.connect() as ring:
        info = ring.info
        print(f"Connected to {info.name} (serial {info.serial}, firmware {info.fw_version})")
        orientation = info.capabilities.orientation
        with ring.stream_imu(profile="realtime", orientation=orientation) as imu:
            for sample in imu:
                ax, ay, az = sample.accel_g
                gx, gy, gz = sample.gyro_dps
                line = f"accel {ax:+.3f} {ay:+.3f} {az:+.3f} g   "
                line += f"gyro {gx:+8.2f} {gy:+8.2f} {gz:+8.2f} dps"
                if sample.orientation is not None:
                    roll, pitch, yaw = sample.orientation.to_euler()
                    line += f"   roll {roll:+7.1f} pitch {pitch:+7.1f} yaw {yaw:+7.1f} deg"
                print(line)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
