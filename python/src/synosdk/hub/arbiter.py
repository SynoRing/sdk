"""Stream arbitration between Hub consumers."""

from ..errors import RingBusy
from ..types import StreamProfile


class Arbiter:
    """Realtime wins over record; incompatible sensor settings are refused.

    Orientation is enabled as soon as one consumer asks for it; the others
    simply receive it too.
    """

    def __init__(self):
        self.profiles = {}
        self.configs = {}

    def profile(self, consumer, value):
        self.profiles[consumer] = StreamProfile(value)
        return self.effective

    @property
    def effective(self):
        values = self.profiles.values()
        if StreamProfile.REALTIME in values:
            return StreamProfile.REALTIME
        if StreamProfile.RECORD in values:
            return StreamProfile.RECORD
        return StreamProfile.IDLE

    @property
    def orientation(self):
        return any(config.orientation for config in self.configs.values())

    def configure(self, consumer, config):
        sensor = (config.odr_hz, config.accel_fs_g, config.gyro_fs_dps)
        for key, other in self.configs.items():
            if key != consumer and sensor != (other.odr_hz, other.accel_fs_g, other.gyro_fs_dps):
                raise RingBusy("Another Hub consumer owns incompatible IMU settings.")
        self.configs[consumer] = config

    def release(self, consumer):
        self.profiles.pop(consumer, None)
        self.configs.pop(consumer, None)
