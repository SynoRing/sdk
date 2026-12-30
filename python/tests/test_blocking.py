"""The blocking top-level API, driven against a fake transport."""

import inspect
import math
import threading
import time

import pytest
from fakes import SERIAL, FakeTransport, orientation_bytes
from test_discovery import SERVICE_UUID, Air

import synosdk
from synosdk import aio
from synosdk._proto import synoring_pb2 as pb


def connect(transport=None, **kwargs):
    kwargs.setdefault("reconnect", None)
    return synosdk.Ring.connect(transport=transport or FakeTransport(), **kwargs)


def emit(ring, channel, message):
    """Inject a notification on the SDK thread, as the BLE stack would."""
    ring._portal.run(ring.transport.emit(channel, message), 2)


def imu_batch(seq, count=1, **fields):
    return pb.ImuBatch(
        t_dev_us=1_000_000 + 4167 * seq,
        odr_hz=240,
        seq=seq,
        samples=[pb.ImuSample(ax=seq, gz=100) for _ in range(count)],
        **fields,
    )


def wait_for(predicate, timeout=2.0):
    deadline = time.monotonic() + timeout
    while not predicate():
        assert time.monotonic() < deadline, "condition not reached"
        time.sleep(0.001)


def test_connect_info_status_and_close():
    t = FakeTransport()
    with connect(t) as ring:
        assert ring.is_connected
        assert ring.info.serial == SERIAL
        assert ring.info.capabilities.orientation
        assert ring.info.capabilities.odr_hz[-2:] == (480, 960)
        status = ring.status()
        assert status.battery.percent is None
        assert status.imu_config == synosdk.ImuConfig()
        assert "connected" in repr(ring) and SERIAL in repr(ring)
        ring.set_name("desk ring", timeout=2)
        assert ring.info.name == "desk ring"
        with pytest.raises(ValueError):
            ring.set_imu_config(odr_hz=99)
    assert not ring.is_connected
    ring.close()  # Closing twice is harmless.
    assert t.names() == ["set_device_name"]


def test_everything_runs_on_one_background_thread():
    main = threading.current_thread()
    threads = []
    with connect() as first, connect() as second:
        with first.stream_imu() as imu:
            imu.on_sample(lambda sample: threads.append(threading.current_thread()))
            emit(first, "imu", imu_batch(0))
            assert imu.read(timeout=2).accel_g[0] == 0
        assert first._portal is second._portal
    assert threads and threads[0] is not main and threads[0].name == "synosdk-loop"
    assert threads[0].daemon


def test_connect_errors_surface_in_the_calling_thread():
    t = FakeTransport()
    t.protocol = 200
    with pytest.raises(synosdk.ProtocolMismatch) as raised:
        connect(t)
    assert raised.value.upgrade == "sdk" and raised.value.device == "0.2.0"
    t = FakeTransport()
    t.protocol = 3
    with pytest.raises(synosdk.ProtocolMismatch, match="0.0.3.*update the firmware"):
        connect(t)
    with pytest.raises(synosdk.RingIdentityChanged):
        connect(serial="SOMEONE-ELSE")


def test_stream_iteration_latest_and_lifecycle():
    t = FakeTransport()
    with connect(t) as ring:
        with ring.stream_imu(profile="realtime", orientation=True) as imu:
            assert imu.latest() is None
            assert imu.config.orientation
            emit(
                ring,
                "imu",
                imu_batch(
                    0, 2, stream_boundary=True, orientation=orientation_bytes((0, 0, 0), (1, 0, 0))
                ),
            )
            samples = iter(imu)
            first, second = next(samples), next(samples)
            assert first.gyro_dps[2] == pytest.approx(7)
            assert first.orientation == (1, 0, 0, 0)
            assert second.orientation == (0, 1, 0, 0)
            assert isinstance(second.orientation, synosdk.Quaternion)
            assert imu.latest() is second
            emit(ring, "imu", imu_batch(1, 2))
            assert imu.read_batch(timeout=2).seq == 1
            stats = imu.stats()
            assert stats.boundaries == 1 and stats.queue_overflow == 0 and stats.drops == 0
        assert t.names() == [
            "set_stream_profile",
            "set_imu_config",
            "start_stream",
            "stop_stream",
            "set_stream_profile",
        ]
        assert t.commands[1].set_imu_config.orientation
        assert "imu" not in t.subs
        # Leaving the block ends iteration instead of hanging.
        assert list(imu) == []
        with pytest.raises(synosdk.RingError, match="closed"):
            imu.read(timeout=0.1)


def test_read_timeout_and_unentered_stream():
    with connect() as ring:
        stream = ring.stream_imu()
        with pytest.raises(synosdk.RingError, match="Enter the stream"):
            stream.latest()
        with stream as imu:
            started = time.monotonic()
            with pytest.raises(synosdk.RingTimeoutError, match="No data"):
                imu.read(timeout=0.05)
            assert time.monotonic() - started < 1
            with pytest.raises(synosdk.RingTimeoutError):
                next(imu.samples(timeout=0.05))


def test_bounded_queue_counts_overflow_and_keeps_the_newest():
    with connect() as ring:
        with ring.stream_imu(maxsize=4) as imu:
            for seq in range(10):
                emit(ring, "imu", imu_batch(seq))
            wait_for(lambda: imu.latest() is not None and imu.latest().accel_g[0] > 0.001)
            wait_for(lambda: imu.stats().queue_overflow == 6)
            assert [imu.read_batch(timeout=1).seq for _ in range(4)] == [6, 7, 8, 9]
            assert imu.stats().queue_overflow == 6
            # Overflow is a host-side count, distinct from batches lost on air.
            assert imu.stats().drops == 0


def test_block_mode_applies_back_pressure_without_losing_batches():
    with connect() as ring:
        with ring.stream_imu(maxsize=2, on_overflow="block") as imu:
            for seq in range(12):
                ring._portal.spawn(ring.transport.emit("imu", imu_batch(seq)))
            time.sleep(0.05)
            assert [imu.read_batch(timeout=2).seq for _ in range(12)] == list(range(12))
            assert imu.stats().queue_overflow == 0
        # A consumer that stops reading must not prevent the stream from closing.
        with ring.stream_imu(maxsize=1, on_overflow="block") as imu:
            for seq in range(8):
                ring._portal.spawn(ring.transport.emit("imu", imu_batch(seq)))
            time.sleep(0.05)
    assert not ring.is_connected


def test_latest_only_stream_has_no_queue_and_no_overflow():
    with connect() as ring:
        with ring.stream_imu(maxsize=0) as imu:
            for seq in range(300):
                emit(ring, "imu", imu_batch(seq))
            wait_for(lambda: imu.latest() is not None and imu.latest().t_dev_us > 2_000_000)
            assert imu.latest().accel_g[0] == pytest.approx(299 * 0.000122)
            assert imu.stats().queue_overflow == 0
            with pytest.raises(synosdk.RingError, match="maxsize=0"):
                imu.read(timeout=0.01)
            with pytest.raises(synosdk.RingError, match="maxsize=0"):
                next(iter(imu))


def test_zero_reports_orientation_relative_to_the_reference():
    half = math.sin(math.radians(45))
    with connect() as ring:
        with ring.stream_imu(orientation=True) as imu:
            with pytest.raises(synosdk.RingError, match="No orientation sample"):
                imu.zero()
            emit(ring, "imu", imu_batch(0, orientation=orientation_bytes((0, 0, half))))
            imu.read(timeout=2)
            commands = len(ring.transport.commands)
            assert imu.zero() == pytest.approx((half, 0, 0, half), abs=1e-4)
            emit(ring, "imu", imu_batch(1, orientation=orientation_bytes((0, 0, half))))
            assert imu.read(timeout=2).orientation == pytest.approx((1, 0, 0, 0), abs=1e-4)
            assert imu.latest().orientation == pytest.approx((1, 0, 0, 0), abs=1e-4)
            imu.clear_zero()
            emit(ring, "imu", imu_batch(2, orientation=orientation_bytes((0, 0, half))))
            assert imu.read(timeout=2).orientation == pytest.approx((half, 0, 0, half), abs=1e-4)
            assert len(ring.transport.commands) == commands


def test_orientation_on_a_ring_without_it_is_unsupported():
    t = FakeTransport()
    t.orientation = False
    with connect(t) as ring:
        with pytest.raises(synosdk.Unsupported, match="orientation"):
            with ring.stream_imu(orientation=True):
                pass
        assert not t.commands
        with ring.stream_imu() as imu:
            emit(ring, "imu", imu_batch(0))
            assert imu.read(timeout=2).orientation is None


def test_blocking_timeout_cancels_the_command():
    t = FakeTransport()
    with connect(t) as ring:
        t.ignore = True
        started = time.monotonic()
        with pytest.raises(synosdk.RingTimeoutError, match="0.05"):
            ring.start_stream(timeout=0.05)
        assert time.monotonic() - started < 1
        wait_for(lambda: not ring._aio._pending)
        # Without an explicit bound the command's own timeout applies.
        with pytest.raises(synosdk.RingTimeoutError, match="timed out after"):
            ring.stop_stream()
        t.ignore = False
        ring.start_stream()


def test_touch_iteration_callbacks_and_gestures():
    seen = []
    with connect() as ring:
        handle = ring.on_touch(seen.append)
        with ring.touch() as frames, ring.touch_events() as gestures:
            wait_for(lambda: "touch" in ring.transport.subs)
            time.sleep(0.02)
            emit(
                ring,
                "touch",
                pb.TouchFrame(t_dev_us=1000, active=True, position=250, sensors=[5, 60, 7]),
            )
            emit(ring, "touch", pb.TouchFrame(t_dev_us=41000, active=False, position=-1))
            frame = frames.read(timeout=2)
            assert frame.active and frame.position == 0.25 and frame.sensors == (5, 60, 7)
            assert next(frames).position is None
            assert gestures.read(timeout=2).kind == "tap"
            assert frames.overflows == 0
            with pytest.raises(synosdk.RingTimeoutError):
                frames.read(timeout=0.02)
        wait_for(lambda: len(seen) == 2)
        assert handle.active
        handle.close()
        wait_for(lambda: not handle.active)
        wait_for(lambda: "touch" not in ring.transport.subs)


def test_blocking_call_inside_a_callback_is_refused_not_deadlocked():
    errors = []

    def callback(frame):
        try:
            ring.status()
        except synosdk.RingError as exc:
            errors.append(str(exc))

    with connect() as ring:
        with ring.on_touch(callback):
            wait_for(lambda: "touch" in ring.transport.subs)
            emit(ring, "touch", pb.TouchFrame(t_dev_us=1, active=True, position=1))
            wait_for(lambda: errors)
        assert "callback" in errors[0]
        assert ring.status().battery is not None  # The session is still healthy.


def test_power_commands_require_confirmation():
    t = FakeTransport()
    with connect(t) as ring:
        for call in (ring.power.standby, ring.power.ship, ring.power.reboot):
            with pytest.raises(ValueError, match="confirm=True"):
                call()
        assert not t.commands
        ring.power.set_policy(synosdk.PowerPolicy(idle_timeout_s=120))
        ring.power.standby(confirm=True)
        assert t.names() == ["set_power_policy", "power"]
        assert t.commands[0].set_power_policy.idle_timeout_s == 120
        assert t.commands[1].power.action == pb.POWER_STANDBY


def test_link_loss_ends_iteration_with_an_error():
    with connect() as ring:
        with ring.stream_imu() as imu:
            emit(ring, "imu", imu_batch(0))
            assert imu.read(timeout=2)
            ring._portal.run(ring.transport.disconnect(), 2)
            with pytest.raises(synosdk.RingDisconnected):
                for _ in imu:
                    pass
        assert not ring.is_connected


def test_record_and_replay_through_the_blocking_api(tmp_path):
    path = tmp_path / "session.jsonl"
    with connect() as ring:
        with ring.record(path) as rec, ring.stream_imu(orientation=True) as imu:
            rec.external("marker", {"label": "start"})
            for seq in range(3):
                emit(
                    ring,
                    "imu",
                    imu_batch(
                        seq,
                        2,
                        stream_boundary=seq == 0,
                        orientation=orientation_bytes((0, 0, 0), (0, 1, 0)),
                    ),
                )
            original = [imu.read(timeout=2) for _ in range(6)]
            assert rec.sample_count == 6
        with pytest.raises(FileExistsError):
            with ring.record(path):
                pass
    with connect(synosdk.ReplayTransport(path)) as replay:
        assert replay.info.serial == SERIAL
        with replay.stream_imu(orientation=True) as imu:
            replayed = list(imu)
    assert [s.t_dev_us for s in replayed] == [s.t_dev_us for s in original]
    assert [s.orientation for s in replayed] == [s.orientation for s in original]
    assert replayed[1].orientation == (0, 0, 1, 0)


def test_events_and_status_feeds():
    with connect() as ring:
        with ring.connection_events() as events, ring.status_updates() as updates:
            assert events.read(timeout=2) == synosdk.Connected(SERIAL)
            ring.set_imu_config(odr_hz=480, batch_size=4)
            assert updates.read(timeout=2).imu_config.odr_hz == 480


def test_scan_uses_the_service_uuid(monkeypatch):
    air = Air().install(monkeypatch)
    air.add("AA:01", "anything", [SERVICE_UUID], rssi=-61)
    air.add("AA:02", "SynoRing_0002", [])
    found = synosdk.scan(timeout=0.1)
    assert found == [synosdk.RingAdvertisement("anything", "AA:01", -61)]


def test_blocking_and_async_apis_use_the_same_names():
    def public(cls):
        return {name for name in dir(cls) if not name.startswith("_")}

    # The async session exposes its collaborators and policy as plain attributes.
    ring = synosdk.Ring
    assert public(aio.Ring) - {"reconnect"} <= public(ring) | {"info", "ota", "power"}
    assert public(ring) - public(aio.Ring) <= {"info", "clock", "transport", "ota", "power"}
    assert public(aio.ImuStream) >= {
        "batches",
        "samples",
        "latest",
        "zero",
        "clear_zero",
        "on_sample",
        "on_batch",
        "stats",
    }
    assert public(synosdk.ImuStream) >= {
        "batches",
        "samples",
        "latest",
        "zero",
        "clear_zero",
        "on_sample",
        "on_batch",
        "stats",
        "read",
        "read_batch",
    }
    for name in (
        "status",
        "set_imu_config",
        "set_profile",
        "set_touch_config",
        "recalibrate_touch",
        "set_name",
        "sync_clock",
        "start_stream",
        "stop_stream",
    ):
        blocking = inspect.signature(getattr(ring, name)).parameters
        asynchronous = inspect.signature(getattr(aio.Ring, name)).parameters
        assert list(blocking) == [*asynchronous, "timeout"], name
        assert not inspect.iscoroutinefunction(getattr(ring, name))
    for owner, names in (
        (synosdk._blocking.Power, ("standby", "ship", "reboot", "set_policy")),
        (synosdk._blocking.Ota, ("images", "upgrade")),
    ):
        for name in names:
            assert callable(getattr(owner, name)), name
    stream = inspect.signature(ring.stream_imu).parameters
    assert list(stream)[:6] == list(inspect.signature(aio.Ring.stream_imu).parameters)
    assert ring.connect.__func__.__kwdefaults__ == aio.Ring.connect.__func__.__kwdefaults__
