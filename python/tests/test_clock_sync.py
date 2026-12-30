import asyncio
import time

import pytest
from fakes import TimedDevice, wait_until

from synosdk import codec
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.clock import DeviceClock
from synosdk.recording.reader import read_frames, read_rows
from synosdk.types import ImuConfig, ReconnectPolicy


def probe(x=1, delay=0.01, process=0.2, slope=1, offset=100, boot="0000000000000001"):
    return dict(
        d2=round(x * 1e6),
        d3=round((x + process) * 1e6),
        h0=offset + slope * x - delay / 2,
        h1=offset + slope * (x + process) + delay / 2,
        boot_id=boot,
    )


def test_four_timestamps_remove_processing_and_choose_low_delay():
    c = DeviceClock()
    c.set_boot("0000000000000001")
    result = c.calibrate([probe(delay=0.1), probe(delay=0.008)])
    assert result.method == "four_timestamp"
    assert result.rtt_us == pytest.approx(8000)
    assert c.offset == pytest.approx(100)
    assert sum(p["selected"] for p in result.probes) == 1
    c.observe(2_000_000, 900)  # Slow BLE packet must not change active mapping.
    assert c.offset == pytest.approx(100)
    assert c.snapshot(result.calibrated_mono + 61)["state"] == "stale"
    assert c.snapshot(result.calibrated_mono + 1)["uncertainty_us"] > result.uncertainty_us


def test_drift_boot_and_invalid_probes():
    c = DeviceClock()
    c.set_boot("0000000000000001")
    for x in (1, 31, 61, 91):
        result = c.calibrate([probe(x, slope=1.00004)])
    assert result.drift_ppm == pytest.approx(40, abs=0.001)
    assert c.offset == pytest.approx(100)
    with pytest.raises(ValueError):
        c.calibrate([dict(probe(), d3=0)])
    assert c.set_boot("0000000000000002")
    assert c.calibration is None and c.slope == 1
    assert not c.set_boot("0000000000000001")


def test_stream_boundary_retains_mapping_and_retired_packets_are_rejected():
    c = DeviceClock()
    c.set_boot("0000000000000001")
    calibration = c.calibrate([probe()])
    data = pb.ImuBatch(
        boot_id=1,
        t_dev_us=2_000_000,
        stream_boundary=True,
        odr_hz=240,
        samples=[pb.ImuSample(ax=1)],
    )
    frame = codec.imu(data.SerializeToString(), ImuConfig(), c, 102.02)
    assert c.calibration is calibration
    assert frame.boot_id == "0000000000000001"
    assert frame.calibration_id == calibration.calibration_id
    assert frame.t_host - c.wall_delta == pytest.approx(102)
    assert frame.samples[0].t_arrival_mono == 102.02
    c.set_boot("0000000000000002")
    assert codec.imu(data.SerializeToString(), ImuConfig(), c, 103) is None


async def test_auto_connect_freshness_and_reconnect():
    t = TimedDevice()
    async with Ring.connect(transport=t, reconnect=ReconnectPolicy(initial_backoff_s=0.001)) as r:
        assert r.clock.snapshot()["state"] == "synced"
        assert len(t.commands) == 8
        await r.ensure_clock()
        assert len(t.commands) == 8
        previous = r.clock.calibration_id
        await t.disconnect()
        await wait_until(lambda: r.clock.calibration_id != previous)
        assert r.clock.boot_id == "0000000000000001"
        t.boot = 2
        await t.disconnect()
        await wait_until(lambda: r.clock.boot_id == "0000000000000002" and r.clock.calibration)
    assert r._clock_task.done() and r._reader.done()


async def test_sync_clock_without_usable_timestamps_fails_and_keeps_the_error():
    t = TimedDevice()
    async with Ring.connect(transport=t, reconnect=None) as r:
        # A reply without a transmit timestamp cannot form a four-timestamp probe.
        async def reply_without_tx(data):
            cmd = pb.Command.FromString(data)
            await t.emit(
                "event",
                pb.Event(
                    time_reply=pb.TimeReply(req_id=cmd.req_id, t_dev_us=5_000_000, boot_id=t.boot)
                ),
            )
            await t.emit("event", pb.Event(ack=pb.Ack(req_id=cmd.req_id)))

        t.write = reply_without_tx
        with pytest.raises(ValueError, match="four-timestamp"):
            await r.sync_clock()
        assert "four-timestamp" in r.clock.snapshot()["error"]


@pytest.mark.parametrize("fmt", ["jsonl", "bin"])
async def test_recorded_clock_and_arrivals_survive_replay(tmp_path, fmt):
    t = TimedDevice()
    path = tmp_path / ("session." + fmt)
    async with Ring.connect(transport=t, reconnect=None) as r:
        async with r.record(path, fmt, channels={"imu", "touch"}) as rec:
            result = await r.sync_clock()
            dev = round((time.monotonic() + 100) * 1e6)
            await t.emit(
                "imu",
                pb.ImuBatch(
                    boot_id=1,
                    t_dev_us=dev,
                    odr_hz=240,
                    stream_boundary=True,
                    samples=[pb.ImuSample(ax=1), pb.ImuSample(ax=2)],
                ),
            )
            await t.emit("touch", pb.TouchFrame(boot_id=1, t_dev_us=dev, active=True, position=500))
            await wait_until(lambda: rec.sample_count == 2)
            await asyncio.sleep(0.001)
    rows = list(read_rows(path))
    assert rows[0]["hdr"]["clock"]["method"] == "four_timestamp"
    assert any(row.get("ch") == "clock_sync" for row in rows)
    frames = list(read_frames(path))
    imu = next(f[1] for f in frames if not isinstance(f, dict) and f[0] == "imu")
    touch = next(f[1] for f in frames if not isinstance(f, dict) and f[0] == "touch")
    assert imu.boot_id == touch.boot_id == "0000000000000001"
    assert imu.calibration_id == touch.calibration_id == result.calibration_id
    assert imu.samples[0].t_arrival_mono is not None
    assert imu.samples[0].t_host == touch.t_host
    assert imu.samples[1].t_host > imu.samples[0].t_host
