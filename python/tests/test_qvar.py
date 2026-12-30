"""The Qvar channel of IMU samples: decoding, recordings, replay and the Hub."""

import asyncio
import json

import pytest
from fakes import FakeTransport

from synosdk import ReplayTransport, codec
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.clock import DeviceClock
from synosdk.recording.reader import info_from_dict, read_frames, read_rows
from synosdk.types import ImuConfig


def qvar_ring(qvar=True):
    t = FakeTransport()
    t.qvar = qvar
    return t


def batch(seq=0):
    return pb.ImuBatch(
        seq=seq,
        t_dev_us=1000000 + seq * 8334,
        odr_hz=240,
        stream_boundary=seq == 0,
        samples=[pb.ImuSample(ax=100, qvar=156), pb.ImuSample(ax=100, qvar=-78)],
    )


async def test_qvar_is_decoded_to_millivolts():
    t = qvar_ring()
    async with Ring.connect(transport=t, reconnect=None) as ring:
        assert ring.info.capabilities.qvar is True
        async with ring.stream_imu() as stream:
            await t.emit("imu", batch())
            got = await asyncio.wait_for(anext(stream.batches()), 1)
            assert stream.latest().qvar_mv == pytest.approx(-1.0)
    assert [s.qvar_mv for s in got.samples] == pytest.approx([2.0, -1.0])


async def test_no_qvar_without_the_capability():
    t = qvar_ring(False)
    async with Ring.connect(transport=t, reconnect=None) as ring:
        assert ring.info.capabilities.qvar is False
        async with ring.stream_imu() as stream:
            await t.emit("imu", batch())
            got = await asyncio.wait_for(anext(stream.batches()), 1)
    assert [s.qvar_mv for s in got.samples] == [None, None]


def test_codec_scale_and_sign():
    raw = pb.ImuBatch(
        odr_hz=240, samples=[pb.ImuSample(qvar=v) for v in (0, 1, -1, 32767, -32768)]
    ).SerializeToString()
    decoded = codec.imu(raw, ImuConfig(), DeviceClock(), 1.0, qvar=True)
    assert [s.qvar_mv for s in decoded.samples] == [0, 1 / 78, -1 / 78, 32767 / 78, -32768 / 78]
    assert codec.QVAR_LSB_PER_MV == 78
    # A batch from a ring that predates the field decodes as zero counts.
    old = pb.ImuBatch(odr_hz=240, samples=[pb.ImuSample(ax=1)]).SerializeToString()
    assert b"\x38" not in old  # tag of field 7
    assert codec.imu(old, ImuConfig(), DeviceClock(), 1.0, qvar=True).samples[0].qvar_mv == 0


@pytest.mark.parametrize("fmt", ["jsonl", "bin"])
@pytest.mark.parametrize("qvar", [True, False])
async def test_qvar_survives_record_and_replay(tmp_path, fmt, qvar):
    path = tmp_path / ("qvar." + fmt)
    t = qvar_ring(qvar)
    async with Ring.connect(transport=t, reconnect=None) as ring, ring.record(path, fmt):
        async with ring.stream_imu() as stream:
            for seq in range(2):
                await t.emit("imu", batch(seq))
                await anext(stream.batches())
    async with Ring.connect(transport=ReplayTransport(path), reconnect=None) as ring:
        assert ring.info.capabilities.qvar is qvar
        async with ring.stream_imu() as stream:
            batches = [b async for b in stream.batches()]
    values = [s.qvar_mv for b in batches for s in b.samples]
    assert values == (pytest.approx([2.0, -1.0] * 2) if qvar else [None] * 4)


def test_recordings_made_before_qvar_stay_readable(tmp_path):
    info = codec.json_value(codec.info(pb.DeviceInfo(proto_version=100).SerializeToString()))
    del info["capabilities"]["qvar"]
    assert info_from_dict(info).capabilities.qvar is False
    path = tmp_path / "old.jsonl"
    row = {"ch": "imu", "t_dev_us": 5, "t_host": 2.0, "accel_g": [0, 0, 1], "gyro_dps": [0, 0, 0]}
    row |= {"seq": 0, "boundary": True, "odr_hz": 240, "batch_samples": 1}
    path.write_text(
        json.dumps({"hdr": {"t0_host": 1.0, "info": info}}) + "\n" + json.dumps(row) + "\n"
    )
    assert [r for r in read_rows(path) if r.get("ch") == "imu"] == [row]
    frames = [f for f in read_frames(path) if not isinstance(f, dict)]
    assert len(frames) == 1 and frames[0][0] == "imu"
    sample = frames[0][1].samples[0]
    assert sample.qvar_mv is None and sample.accel_g == (0, 0, 1)


async def test_qvar_through_the_hub():
    pytest.importorskip("websockets", reason="the Hub needs the 'hub' extra (websockets)")
    from synosdk.aio import Hub, HubTransport

    t = qvar_ring()
    async with Ring.connect(transport=t, reconnect=None) as source:
        async with Hub(source, port=0) as hub:
            async with Ring.connect(
                transport=HubTransport(f"ws://127.0.0.1:{hub.port}"), reconnect=None
            ) as ring:
                assert ring.info.capabilities.qvar is True
                async with ring.stream_imu() as stream:
                    await t.emit("imu", batch())
                    got = await asyncio.wait_for(anext(stream.batches()), 2)
                    assert [s.qvar_mv for s in got.samples] == pytest.approx([2.0, -1.0])
