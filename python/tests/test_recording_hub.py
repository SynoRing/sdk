import asyncio

import pytest
from fakes import FakeTransport, orientation_bytes

from synosdk import ReplayTransport, RingBusy, RingCommandError, Unsupported, __version__
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.hub.arbiter import Arbiter
from synosdk.protocol import PROTO_VERSION
from synosdk.recording.binary import read_binary
from synosdk.recording.reader import read_rows
from synosdk.types import ImuConfig, StreamProfile


@pytest.mark.parametrize("fmt", ["jsonl", "bin"])
async def test_roundtrip_recording(tmp_path, fmt):
    path = tmp_path / ("test." + fmt)
    t = FakeTransport()
    recorded = []
    async with Ring.connect(transport=t, reconnect=None) as ring, ring.record(path, fmt) as rec:
        async with ring.stream_imu() as stream:
            rec.external("touchpad", {"x": 12, "down": True})
            for seq in range(3):
                await t.emit(
                    "imu",
                    pb.ImuBatch(
                        seq=seq,
                        t_dev_us=1000000 + seq * 8334,
                        odr_hz=240,
                        stream_boundary=seq == 0,
                        samples=[pb.ImuSample(ax=100), pb.ImuSample(az=8200)],
                    ),
                )
                recorded.append(await anext(stream.batches()))
    records = list(read_rows(path))
    assert records[0]["hdr"]["proto"] == PROTO_VERSION
    assert records[0]["hdr"]["sdk"] == __version__
    assert any(r.get("ch") == "touchpad" for r in records)
    async with Ring.connect(transport=ReplayTransport(path), reconnect=None) as ring:
        async with ring.stream_imu() as stream:
            batches = [b async for b in stream.batches()]
    assert len(batches) == 3
    assert [b.seq for b in batches] == [0, 1, 2]
    assert batches[0].samples[0].accel_g[0] == pytest.approx(0.0122)
    assert sum(len(b.samples) for b in batches) == 6
    assert [b.t_host for b in batches] == [b.t_host for b in recorded]
    for replayed, original in zip(batches, recorded):
        assert [s.t_dev_us for s in replayed.samples] == [s.t_dev_us for s in original.samples]
        assert [s.t_host for s in replayed.samples] == pytest.approx(
            [s.t_host for s in original.samples], abs=2e-6, rel=0
        )


@pytest.mark.parametrize("fmt", ["jsonl", "bin"])
async def test_orientation_survives_recording_and_replay(tmp_path, fmt):
    path = tmp_path / ("orientation." + fmt)
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=None) as ring, ring.record(path, fmt):
        async with ring.stream_imu(orientation=True) as stream:
            await t.emit(
                "imu",
                pb.ImuBatch(
                    seq=0,
                    t_dev_us=1000000,
                    odr_hz=240,
                    stream_boundary=True,
                    samples=[pb.ImuSample(ax=1), pb.ImuSample(ax=2)],
                    orientation=orientation_bytes((0.5, 0.5, 0.5), (0.0, 0.0, 1.0)),
                ),
            )
            original = await anext(stream.batches())
            # Zeroing is SDK-side: it must not change what gets recorded.
            stream.zero()
            await t.emit(
                "imu",
                pb.ImuBatch(
                    seq=1,
                    t_dev_us=1008333,
                    odr_hz=240,
                    samples=[pb.ImuSample(ax=3)],
                    orientation=orientation_bytes((0.0, 0.0, 1.0)),
                ),
            )
            zeroed = await anext(stream.batches())
            assert zeroed.samples[0].orientation == pytest.approx((1, 0, 0, 0), abs=1e-4)
    async with Ring.connect(transport=ReplayTransport(path), reconnect=None) as ring:
        assert ring.info.capabilities.orientation
        async with ring.stream_imu(orientation=True) as stream:
            batches = [b async for b in stream.batches()]
    assert [s.orientation for s in batches[0].samples] == [
        pytest.approx(s.orientation, abs=1e-12) for s in original.samples
    ]
    assert batches[1].samples[0].orientation == pytest.approx((0, 0, 0, 1), abs=1e-4)


def test_truncated_binary_rejected(tmp_path):
    path = tmp_path / "bad.bin"
    path.write_bytes(b"\x10\x00\x00\x00abc")
    with pytest.raises(ValueError, match="Truncated"):
        list(read_binary(path))


async def test_binary_recording_preserves_config_change_before_next_status_notify(tmp_path):
    path = tmp_path / "range.bin"
    transport = FakeTransport()
    async with Ring.connect(transport=transport, reconnect=None) as ring, ring.record(path, "bin"):
        async with ring.stream_imu() as stream:
            await ring.set_imu_config(accel_fs_g=2, gyro_fs_dps=250)
            await transport.emit(
                "imu",
                pb.ImuBatch(
                    t_dev_us=1000000,
                    odr_hz=240,
                    stream_boundary=True,
                    samples=[pb.ImuSample(ax=1000, gz=1000)],
                ),
            )
            original = await anext(stream.batches())
    async with Ring.connect(transport=ReplayTransport(path)) as replay:
        async with replay.stream_imu() as stream:
            captured = await anext(stream.batches())
    assert captured.samples[0].accel_g == original.samples[0].accel_g
    assert captured.samples[0].gyro_dps == original.samples[0].gyro_dps


async def test_replay_is_read_only(tmp_path):
    path = tmp_path / "readonly.jsonl"
    async with Ring.connect(transport=FakeTransport(), reconnect=None) as ring:
        async with ring.record(path):
            pass
    async with Ring.connect(transport=ReplayTransport(path)) as replay:
        with pytest.raises(RingCommandError, match="read-only"):
            await replay.set_name("nope")
        with pytest.raises(ValueError, match="direct BLE"):
            await replay.sync_clock()


def test_hub_arbitration():
    a = Arbiter()
    assert a.profile("a", StreamProfile.RECORD) == StreamProfile.RECORD
    assert a.profile("b", StreamProfile.REALTIME) == StreamProfile.REALTIME
    a.configure("a", ImuConfig())
    assert not a.orientation
    with pytest.raises(RingBusy):
        a.configure("b", ImuConfig(odr_hz=120))
    a.configure("b", ImuConfig(orientation=True))
    assert a.orientation
    a.release("b")
    assert a.effective == StreamProfile.RECORD
    assert not a.orientation


async def test_hub_transport_end_to_end():
    pytest.importorskip("websockets", reason="the Hub needs the 'hub' extra (websockets)")
    from synosdk.aio import Hub, HubTransport

    transport = FakeTransport()
    async with Ring.connect(transport=transport, reconnect=None) as source:
        async with Hub(source, port=0) as hub:
            async with Ring.connect(
                transport=HubTransport(f"ws://127.0.0.1:{hub.port}"), reconnect=None
            ) as ring:
                assert ring.info.serial == source.info.serial
                async with ring.stream_imu(orientation=True) as stream:
                    await transport.emit(
                        "imu",
                        pb.ImuBatch(
                            seq=0,
                            t_dev_us=1000000,
                            odr_hz=240,
                            stream_boundary=True,
                            samples=[pb.ImuSample(ax=100), pb.ImuSample(ax=200)],
                            orientation=orientation_bytes((0.0, 0.0, 0.0), (1.0, 0.0, 0.0)),
                        ),
                    )
                    batch = await asyncio.wait_for(anext(stream.batches()), 2)
                    assert len(batch.samples) == 2
                    assert batch.samples[1].accel_g[0] == pytest.approx(0.0244)
                    assert batch.samples[0].orientation == pytest.approx((1, 0, 0, 0))
                    assert batch.samples[1].orientation == pytest.approx((0, 1, 0, 0))
                    assert source._status.imu_config.orientation


async def test_hub_without_websockets_fails_with_install_hint(monkeypatch):
    import builtins

    real_import = builtins.__import__

    def no_websockets(name, *args, **kwargs):
        if name.split(".")[0] == "websockets":
            raise ImportError("No module named 'websockets'")
        return real_import(name, *args, **kwargs)

    monkeypatch.setattr(builtins, "__import__", no_websockets)
    from synosdk import RingError
    from synosdk.aio import Hub, HubTransport

    async with Ring.connect(transport=FakeTransport(), reconnect=None) as ring:
        with pytest.raises(RingError, match=r"synosdk\[hub\]"):
            async with Hub(ring, port=0):
                pass
    with pytest.raises(RingError, match=r"synosdk\[hub\]"):
        async with Ring.connect(transport=HubTransport("ws://127.0.0.1:9"), reconnect=None):
            pass


async def test_unsupported_orientation_is_a_clear_error_everywhere():
    t = FakeTransport()
    t.orientation = False
    async with Ring.connect(transport=t, reconnect=None) as ring:
        assert not ring.info.capabilities.orientation
        with pytest.raises(Unsupported, match="orientation"):
            async with ring.stream_imu(orientation=True):
                pass
        with pytest.raises(Unsupported, match="orientation"):
            async with ring.stream_imu(ImuConfig(orientation=True)):
                pass
        with pytest.raises(Unsupported, match="orientation"):
            await ring.set_imu_config(orientation=True)
        # Nothing was sent and the connection is still usable for a plain stream.
        assert not t.commands and "imu" not in t.subs and ring._stream is None
        async with ring.stream_imu():
            pass
