import asyncio

import pytest
from fakes import FakeTransport

import synosdk
from synosdk import (
    MAX_PROTO_VERSION,
    MIN_PROTO_VERSION,
    ProtocolMismatch,
    RingCommandError,
    RingDisconnected,
    RingIdentityChanged,
    RingTimeoutError,
)
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.clock import DeviceClock
from synosdk.protocol import (
    PROTO_VERSION,
    PROTOCOL_VERSION,
    check_protocol_version,
    format_protocol_range,
    format_protocol_version,
)
from synosdk.stats import Subscription
from synosdk.types import Disconnected, Reconnecting, ReconnectPolicy


async def test_commands_and_early_replies():
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=None) as r:
        assert (await r.status()).battery.percent is None
        await asyncio.gather(*(r._command("get_device_time", reply="time_reply") for _ in range(8)))
        await r.set_name("测试戒指")
        assert r.info.name == "测试戒指"
        assert len({c.req_id for c in t.commands}) == len(t.commands)
        n = len(t.commands)
        with pytest.raises(ValueError):
            await r.set_name("x" * 27)
        with pytest.raises(ValueError):
            await r.set_imu_config(odr_hz=99)
        assert len(t.commands) == n
        t.error = pb.ACK_ERR_RANGE
        with pytest.raises(RingCommandError):
            await r.start_stream()
        t.ignore = True
        with pytest.raises(RingTimeoutError):
            await r._command("stop_stream", timeout=0.02)
        assert not r._pending


def test_supported_range_is_every_patch_of_the_generated_schema_version():
    # Built for 0.1.1 (wire value 101); accepts 0.1.x, wire values 100..199.
    assert pb.PROTO_VERSION == PROTO_VERSION == 101
    assert (MIN_PROTO_VERSION, MAX_PROTO_VERSION) == (100, 199)
    assert (
        MIN_PROTO_VERSION == PROTO_VERSION // 100 * 100
        and MAX_PROTO_VERSION == MIN_PROTO_VERSION + 99
    )
    assert synosdk.PROTOCOL_VERSION == PROTOCOL_VERSION == "0.1.1"
    for version in range(MIN_PROTO_VERSION, MAX_PROTO_VERSION + 1):
        check_protocol_version(version)


def test_wire_versions_format_as_major_minor_patch():
    assert synosdk.format_protocol_version is format_protocol_version
    cases = {0: "0.0.0", 3: "0.0.3", 100: "0.1.0", 102: "0.1.2", 199: "0.1.99", 200: "0.2.0"}
    cases |= {10000: "1.0.0", 12345: "1.23.45"}
    for wire, text in cases.items():
        assert format_protocol_version(wire) == text
    assert format_protocol_range(100, 199) == "0.1.x"
    assert format_protocol_range(10200, 10299) == "1.2.x"
    assert format_protocol_range(100, 100) == "0.1.0"
    assert format_protocol_range(100, 299) == "0.1.0 to 0.2.99"


@pytest.mark.parametrize("version", [100, 101, 150, 199])
async def test_every_patch_of_the_supported_minor_connects(version):
    t = FakeTransport()
    t.protocol = version
    async with Ring.connect(transport=t, reconnect=None) as ring:
        assert ring.info.proto_version == version
        assert ring.info.protocol == format_protocol_version(version)


@pytest.mark.parametrize(
    "version,dotted,side,advice",
    [
        (0, "0.0.0", "firmware", "update the firmware"),
        (2, "0.0.2", "firmware", "update the firmware"),  # older, non-public firmware
        (3, "0.0.3", "firmware", "update the firmware"),
        (99, "0.0.99", "firmware", "update the firmware"),
        (200, "0.2.0", "sdk", "update the SDK"),
        (10000, "1.0.0", "sdk", "update the SDK"),
    ],
)
async def test_protocol_version_outside_range_names_the_side_to_upgrade(
    version, dotted, side, advice
):
    t = FakeTransport()
    t.protocol = version
    with pytest.raises(ProtocolMismatch) as raised:
        async with Ring.connect(transport=t):
            pass
    error = raised.value
    assert error.device == dotted and error.device_wire == version
    assert error.supported == "0.1.x"
    assert error.supported_wire == (MIN_PROTO_VERSION, MAX_PROTO_VERSION)
    assert error.upgrade == side
    assert str(error) == (
        f"Protocol mismatch: ring speaks protocol {dotted}, this SDK supports 0.1.x: {advice}."
    )
    assert not t.commands


async def test_stream_lifecycle_conversion_and_boundary():
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=None) as r:
        async with r.stream_imu() as stream:
            await t.emit(
                "imu",
                pb.ImuBatch(
                    t_dev_us=1000000,
                    odr_hz=240,
                    seq=0,
                    stream_boundary=True,
                    sample_period_us=4150.5,
                    samples=[pb.ImuSample(ax=8197, gz=100), pb.ImuSample(ax=8197)],
                ),
            )
            batch = await asyncio.wait_for(anext(stream.batches()), 1)
            assert batch.samples[0].accel_g[0] == pytest.approx(1, abs=0.001)
            assert batch.samples[0].gyro_dps[2] == pytest.approx(7)
            # 4150.5 rounds half to even.
            assert batch.samples[1].t_dev_us == 1004150
            assert batch.samples[0].orientation is None
            assert stream.stats().boundaries == 1
            assert stream.latest() == batch.samples[1]
        assert t.names() == [
            "set_stream_profile",
            "set_imu_config",
            "start_stream",
            "stop_stream",
            "set_stream_profile",
        ]
        assert not t.commands[1].set_imu_config.orientation
        assert "imu" not in t.subs


async def test_stream_without_queue_serves_latest_and_callbacks_only():
    t = FakeTransport()
    seen = []
    async with Ring.connect(transport=t, reconnect=None) as r:
        async with r.stream_imu(maxsize=0) as stream:
            stream.on_sample(seen.append)
            assert stream.latest() is None
            for seq in range(200):
                await t.emit(
                    "imu",
                    pb.ImuBatch(
                        t_dev_us=1000 * seq, odr_hz=240, seq=seq, samples=[pb.ImuSample(ax=seq)]
                    ),
                )
            while len(seen) < 200:
                await asyncio.sleep(0.001)
            assert stream.latest() is seen[-1]
            assert stream.stats().queue_overflow == 0
            with pytest.raises(Exception, match="maxsize=0"):
                stream.batches()


async def test_queue_overflow_is_counted_not_silent():
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=None) as r:
        async with r.stream_imu(maxsize=4) as stream:
            for seq in range(10):
                await t.emit(
                    "imu",
                    pb.ImuBatch(
                        t_dev_us=1000 * seq, odr_hz=240, seq=seq, samples=[pb.ImuSample(ax=seq)]
                    ),
                )
            while stream.latest() is None or stream.latest().t_dev_us != 9000:
                await asyncio.sleep(0.001)
            assert stream.stats().queue_overflow == 6
            assert (await anext(stream.batches())).seq == 6


async def test_overflow_drop_oldest_and_block():
    s = Subscription(2)
    for n in range(4):
        await s.put(n)
    assert s.dropped == 2
    assert await anext(s) == 2
    b = Subscription(1, "block")
    await b.put(1)
    task = asyncio.create_task(b.put(2))
    await asyncio.sleep(0)
    assert not task.done()
    assert await anext(b) == 1
    await task
    assert await anext(b) == 2


async def test_closing_full_blocking_subscription_releases_producer():
    sub = Subscription(1, "block")
    await sub.put(1)
    blocked = asyncio.create_task(sub.put(2))
    await asyncio.sleep(0)
    sub.close()
    await asyncio.wait_for(blocked, 1)
    assert await anext(sub) == 1
    with pytest.raises(StopAsyncIteration):
        await anext(sub)


def test_clock_monotonic_and_drift():
    c = DeviceClock()
    mapped = []
    for i in range(10000):
        dev = i * 10000
        arrival = 100 + dev / 1e6 * 1.00004 + (i % 31) * 0.0001
        c.observe(dev, arrival)
        mapped.append(c.map(dev))
    assert all(b > a for a, b in zip(mapped, mapped[1:]))
    assert abs(c.slope - 1.00004) < 0.000015
    old = c.slope
    c.reset()
    assert c.slope == old


def test_clock_recovers_from_delayed_first_packet():
    c = DeviceClock()
    previous = 0
    for dev, arrival in [(1000000, 100.6), (1500000, 100.61), (2000000, 101.01)]:
        c.observe(dev, arrival)
        mapped = c.map(dev)
        assert previous < mapped <= arrival + c.wall_delta + 1e-6
        previous = mapped


async def test_reconnect_identity_and_inflight_command():
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=ReconnectPolicy(initial_backoff_s=0.001)) as r:
        events = r.connection_events()
        await anext(events)
        t.ignore = True
        command = asyncio.create_task(r.start_stream())
        while not t.commands:
            await asyncio.sleep(0)
        t.serial = "OTHER"
        await t.disconnect()
        with pytest.raises(RingDisconnected):
            await command
        assert isinstance(await anext(events), Disconnected)
        assert isinstance(await anext(events), Reconnecting)
        with pytest.raises(RingIdentityChanged):
            await asyncio.wait_for(anext(events), 1)
        assert len(t.commands) == 1


async def test_reconnect_restores_stream_without_waiting_for_unsolicited_packet():
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=ReconnectPolicy(initial_backoff_s=0.001)) as r:
        async with r.stream_imu(orientation=True) as stream:
            await t.disconnect()

            async def restored():
                while len(t.commands) < 6:
                    await asyncio.sleep(0.001)
                await r._restore_task

            await asyncio.wait_for(restored(), 1)
            await t.emit(
                "imu", pb.ImuBatch(t_dev_us=2000000, odr_hz=240, samples=[pb.ImuSample(ax=1)])
            )
            batch = await asyncio.wait_for(anext(stream.batches()), 1)
            assert batch.stream_boundary
            assert t.names()[3:] == ["set_stream_profile", "set_imu_config", "start_stream"]
            # Orientation is part of what gets restored.
            assert t.commands[4].set_imu_config.orientation


async def test_requested_serial_is_verified_on_any_transport():
    t = FakeTransport()
    with pytest.raises(RingIdentityChanged, match="Expected serial WANTED"):
        async with Ring.connect(transport=t, serial="WANTED", reconnect=None):
            pass
    async with Ring.connect(transport=FakeTransport(), serial=t.serial, reconnect=None) as r:
        assert r.info.serial == t.serial


@pytest.mark.parametrize("action", ["standby", "ship", "reboot"])
async def test_power_actions_that_drop_the_link_need_confirmation(action):
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=None) as r:
        call = getattr(r.power, action)
        with pytest.raises(ValueError, match="confirm=True"):
            await call()
        with pytest.raises(ValueError, match="confirm=True"):
            await call(confirm="yes")
        assert not t.commands
        t.error = pb.ACK_ERR_RANGE
        with pytest.raises(RingCommandError):
            await call(confirm=True)
        assert t.names() == ["power"]
        assert (
            t.commands[0].power.action
            == {
                "standby": pb.POWER_STANDBY,
                "ship": pb.POWER_SHIP,
                "reboot": pb.POWER_REBOOT_SOFT,
            }[action]
        )
        # A refused command must not be reported as a deliberate disconnect.
        assert r._disconnect_reason is None


async def test_confirmed_standby_ends_the_session_without_reconnecting():
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=ReconnectPolicy(initial_backoff_s=0.001)) as r:
        events = r.connection_events()
        await anext(events)
        await r.power.standby(confirm=True)
        await t.disconnect()
        event = await asyncio.wait_for(anext(events), 1)
        assert event == Disconnected("STANDBY")
        with pytest.raises(RingDisconnected):
            await asyncio.wait_for(anext(events), 1)
        assert t.names() == ["power"]


async def test_touch_frames_and_gestures():
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=None) as r:
        frames, gestures = r.touch(), r.touch_events()
        first = asyncio.ensure_future(anext(frames))
        gesture = asyncio.ensure_future(anext(gestures))
        while "touch" not in t.subs:
            await asyncio.sleep(0.001)
        await asyncio.sleep(0.01)
        await t.emit(
            "touch", pb.TouchFrame(t_dev_us=1000, active=True, position=250, sensors=[1, 2, 3])
        )
        await t.emit("touch", pb.TouchFrame(t_dev_us=51000, active=False, position=-1))
        frame = await asyncio.wait_for(first, 1)
        assert frame.active and frame.position == 0.25 and frame.sensors == (1, 2, 3)
        released = await asyncio.wait_for(anext(frames), 1)
        assert not released.active and released.position is None
        event = await asyncio.wait_for(gesture, 1)
        assert event.kind == "tap" and event.position == 0.25
        await frames.aclose()
        await gestures.aclose()
        assert "touch" not in t.subs


async def test_on_touch_callback_and_handle():
    t = FakeTransport()
    seen = []
    async with Ring.connect(transport=t, reconnect=None) as r:
        handle = r.on_touch(seen.append)
        while "touch" not in t.subs:
            await asyncio.sleep(0.001)
        await t.emit("touch", pb.TouchFrame(t_dev_us=1000, active=True, position=500))
        while not seen:
            await asyncio.sleep(0.001)
        assert seen[0].position == 0.5
        handle.close()
        while handle.active:
            await asyncio.sleep(0.001)
        assert "touch" not in t.subs
