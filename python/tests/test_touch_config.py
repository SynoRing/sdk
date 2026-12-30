from dataclasses import asdict, replace

import pytest
from fakes import FakeTransport

from synosdk import RingCommandError, TouchConfig, codec
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.recording.reader import status_from_dict


class TouchTransport(FakeTransport):
    config = TouchConfig()

    async def read(self, channel):
        data = await super().read(channel)
        if channel == "status":
            p = pb.DeviceStatus.FromString(data)
            p.touch_config.CopyFrom(pb.TouchConfig(**asdict(self.config)))
            return p.SerializeToString()
        return data

    async def write(self, data):
        cmd = pb.Command.FromString(data)
        if cmd.WhichOneof("cmd") == "set_touch_config" and not self.error:
            self.config = TouchConfig(**codec.command_values(data)[2])
        await super().write(data)


async def test_live_touch_settings_and_readback():
    t = TouchTransport()
    async with Ring.connect(transport=t, reconnect=None) as ring:
        for gain in range(4):
            config = TouchConfig(75, 55, 25, 60, gain)
            assert await ring.set_touch_config(config) == config
            status = await ring.status()
            assert status.touch_config == config
            assert status_from_dict(codec.json_value(status)).touch_config == config
        t.error = pb.ACK_ERR_BUSY
        with pytest.raises(RingCommandError):
            await ring.set_touch_config(TouchConfig())
        assert (await ring.status()).touch_config == config


@pytest.mark.parametrize(
    "changes",
    [
        {"noise_floor": -1},
        {"hold_threshold": 180},
        {"enter_threshold": 256},
        {"noise_floor": 140},
        {"release_ms": 251},
        {"sensitivity": 4},
        {"sensitivity": True},
        {"enter_threshold": 100.5},
    ],
)
async def test_invalid_settings_never_reach_device(changes):
    t = TouchTransport()
    async with Ring.connect(transport=t, reconnect=None) as ring:
        count = len(t.commands)
        with pytest.raises(ValueError):
            await ring.set_touch_config(replace(TouchConfig(), **changes))
        assert len(t.commands) == count


def test_status_without_touch_settings():
    status = codec.status(pb.DeviceStatus().SerializeToString())
    assert status.touch_config is None
    assert status_from_dict(codec.json_value(status)).touch_config is None
