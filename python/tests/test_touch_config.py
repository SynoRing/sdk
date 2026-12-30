from dataclasses import asdict, replace

import pytest
from fakes import FakeTransport

import synosdk
from synosdk import RingCommandError, TouchConfig, Unsupported, codec
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.recording.reader import status_from_dict


class TouchTransport(FakeTransport):
    """A ring with a touch strip.

    With ``protocol = 100`` it behaves like a ring that predates per-electrode
    tuning: it skips the two lists in a request and never reports them.
    """

    config = TouchConfig()
    offsets = (0,) * 6
    gains = (100,) * 6

    @property
    def electrodes(self):
        return self.protocol >= 101

    async def read(self, channel):
        data = await super().read(channel)
        if channel == "status":
            p = pb.DeviceStatus.FromString(data)
            p.touch_config.CopyFrom(pb.TouchConfig(**asdict(self.config)))
            if self.electrodes:
                p.touch_config.electrode_sensitivity_offset.extend(self.offsets)
                p.touch_config.electrode_gain_pct.extend(self.gains)
            return p.SerializeToString()
        return data

    async def write(self, data):
        cmd = pb.Command.FromString(data)
        if cmd.WhichOneof("cmd") == "set_touch_config" and not self.error:
            sent = TouchConfig(**codec.command_values(data)[2])
            offsets = sent.electrode_sensitivity_offset or self.offsets
            if self.electrodes and not all(0 <= sent.sensitivity + v <= 3 for v in offsets):
                self.error = pb.ACK_ERR_RANGE  # as the firmware answers
                try:
                    await super().write(data)
                finally:
                    self.error = 0
                return
            if self.electrodes:
                self.offsets = offsets
                self.gains = sent.electrode_gain_pct or self.gains
            self.config = replace(sent, electrode_sensitivity_offset=(), electrode_gain_pct=())
        await super().write(data)


async def test_live_touch_settings_and_readback():
    t = TouchTransport()
    t.protocol = 100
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


async def test_per_electrode_tuning_round_trip():
    t = TouchTransport()
    async with Ring.connect(transport=t, reconnect=None) as ring:
        # A request without the lists keeps the ring's values and reads them back.
        plain = TouchConfig(75, 55, 25, 60, 1)
        back = await ring.set_touch_config(plain)
        assert back == replace(
            plain, electrode_sensitivity_offset=(0,) * 6, electrode_gain_pct=(100,) * 6
        )
        sent = t.commands[-1].set_touch_config
        assert not sent.electrode_sensitivity_offset and not sent.electrode_gain_pct
        tuned = replace(
            plain,
            electrode_sensitivity_offset=(-1, 0, 1, 0, 0, 2),
            electrode_gain_pct=[222, 100, 100, 100, 100, 25],
        )
        assert tuned.electrode_gain_pct == (222, 100, 100, 100, 100, 25)  # a list is accepted
        assert await ring.set_touch_config(tuned) == tuned
        sent = t.commands[-1].set_touch_config
        assert list(sent.electrode_sensitivity_offset) == [-1, 0, 1, 0, 0, 2]
        assert list(sent.electrode_gain_pct) == [222, 100, 100, 100, 100, 25]
        status = await ring.status()
        assert status.touch_config == tuned
        assert status_from_dict(codec.json_value(status)).touch_config == tuned
        # Thresholds alone: both lists survive.
        assert await ring.set_touch_config(replace(plain, enter_threshold=90)) == replace(
            tuned, enter_threshold=90
        )
        # Only one list given: the other is kept.
        gains = replace(plain, electrode_gain_pct=(100,) * 6)
        assert await ring.set_touch_config(gains) == replace(tuned, electrode_gain_pct=(100,) * 6)
        # The ring rejects a base level that pushes a kept offset out of 0..3.
        with pytest.raises(RingCommandError) as caught:
            await ring.set_touch_config(replace(plain, sensitivity=2))
        assert caught.value.status == pb.ACK_ERR_RANGE
        assert (await ring.status()).touch_config.sensitivity == 1


async def test_per_electrode_tuning_needs_protocol_0_1_1():
    t = TouchTransport()
    t.protocol = 100
    async with Ring.connect(transport=t, reconnect=None) as ring:
        count = len(t.commands)
        for extra in (
            {"electrode_gain_pct": (100,) * 6},
            {"electrode_sensitivity_offset": (0,) * 6},
        ):
            with pytest.raises(Unsupported, match=r"0\.1\.1 or later \(this one speaks 0\.1\.0\)"):
                await ring.set_touch_config(replace(TouchConfig(), **extra))
        assert len(t.commands) == count  # nothing was sent
        back = await ring.set_touch_config(TouchConfig(75, 55, 25, 60, 1))
        assert back.electrode_gain_pct == () and back.electrode_sensitivity_offset == ()


async def test_recalibrate_keeps_settings_and_reports_errors():
    t = TouchTransport()
    async with Ring.connect(transport=t, reconnect=None) as ring:
        config = await ring.set_touch_config(TouchConfig(75, 55, 25, 60, 0))
        assert await ring.recalibrate_touch() == config
        assert t.names()[-1] == "recalibrate_touch"
        assert t.commands[-1].recalibrate_touch == pb.RecalibrateTouch()
        assert (await ring.status()).touch_config == config
        t.error = pb.ACK_ERR_UNSUPPORTED  # what a ring without the command answers
        with pytest.raises(RingCommandError) as caught:
            await ring.recalibrate_touch()
        assert caught.value.status == pb.ACK_ERR_UNSUPPORTED


def test_blocking_ring_recalibrates_touch():
    t = TouchTransport()
    with synosdk.Ring.connect(transport=t, reconnect=None) as ring:
        assert ring.recalibrate_touch(timeout=5) == replace(
            TouchConfig(), electrode_sensitivity_offset=(0,) * 6, electrode_gain_pct=(100,) * 6
        )
        assert t.names()[-1] == "recalibrate_touch"


async def test_per_electrode_tuning_and_recalibration_through_the_hub():
    pytest.importorskip("websockets", reason="the Hub needs the 'hub' extra (websockets)")
    from synosdk.aio import Hub, HubTransport

    t = TouchTransport()
    async with Ring.connect(transport=t, reconnect=None) as source:
        async with Hub(source, port=0) as hub:
            async with Ring.connect(
                transport=HubTransport(f"ws://127.0.0.1:{hub.port}"), reconnect=None
            ) as ring:
                tuned = TouchConfig(
                    75, 55, 25, 60, 1, (-1, 0, 1, 0, 0, 2), (222, 100, 100, 100, 100, 25)
                )
                assert await ring.set_touch_config(tuned) == tuned
                assert await ring.set_touch_config(TouchConfig(90, 55, 25, 60, 1)) == replace(
                    tuned, enter_threshold=90
                )
                assert not t.commands[-1].set_touch_config.electrode_gain_pct
                assert await ring.recalibrate_touch() == replace(tuned, enter_threshold=90)
                assert t.names()[-1] == "recalibrate_touch"
                t.error = pb.ACK_ERR_BUSY
                with pytest.raises(RingCommandError) as caught:
                    await ring.recalibrate_touch()
                assert caught.value.status == pb.ACK_ERR_BUSY


def test_lists_are_stored_as_tuples_and_empty_means_not_given():
    config = TouchConfig(electrode_gain_pct=[100] * 6, electrode_sensitivity_offset=[])
    assert config.electrode_gain_pct == (100,) * 6
    assert replace(config, electrode_gain_pct=[]) == TouchConfig()
    assert hash(config) == hash(replace(config, electrode_gain_pct=(100,) * 6))
    # A recording made before the lists existed has neither key.
    old = {k: v for k, v in asdict(TouchConfig()).items() if not k.startswith("electrode")}
    assert TouchConfig(**old) == TouchConfig()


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
        {"electrode_gain_pct": (100,) * 5},
        {"electrode_gain_pct": (100,) * 7},
        {"electrode_gain_pct": (100,) * 5 + (24,)},
        {"electrode_gain_pct": (100,) * 5 + (401,)},
        {"electrode_gain_pct": (100.0,) * 6},
        {"electrode_sensitivity_offset": (0,) * 5},
        {"electrode_sensitivity_offset": (0,) * 7},
        {"electrode_sensitivity_offset": (0,) * 5 + (1,)},
        {"electrode_sensitivity_offset": (-4, 0, 0, 0, 0, 0)},
        {"electrode_sensitivity_offset": (True, 0, 0, 0, 0, 0)},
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
