import asyncio
import math
import struct

import pytest
from fakes import FakeTransport, orientation_bytes

from synosdk import Quaternion, RingError, Tare, codec
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.clock import DeviceClock
from synosdk.orientation import decode_orientation
from synosdk.types import ImuConfig


def axis_angle(axis, degrees):
    half = math.radians(degrees) / 2
    return Quaternion(math.cos(half), *(math.sin(half) * v for v in axis))


def test_quaternion_is_a_plain_w_x_y_z_tuple():
    q = Quaternion(0.5, 0.5, 0.5, 0.5)
    assert q == (0.5, 0.5, 0.5, 0.5)
    assert (q.w, q.x, q.y, q.z) == tuple(q)
    assert Quaternion() == (1.0, 0.0, 0.0, 0.0)
    assert codec.json_value(q) == [0.5, 0.5, 0.5, 0.5]


def test_conjugate_multiply_and_rotate():
    yaw90 = axis_angle((0, 0, 1), 90)
    pitch90 = axis_angle((0, 1, 0), 90)
    assert yaw90.rotate((1, 0, 0)) == pytest.approx((0, 1, 0))
    assert yaw90.conjugate().rotate((0, 1, 0)) == pytest.approx((1, 0, 0))
    assert yaw90.multiply(yaw90.conjugate()) == pytest.approx((1, 0, 0, 0))
    assert yaw90 * yaw90 == pytest.approx(axis_angle((0, 0, 1), 180))
    # a * b applies b first: pitch about Y, then yaw about Z.
    combined = yaw90 * pitch90
    assert combined.rotate((1, 0, 0)) == pytest.approx(yaw90.rotate(pitch90.rotate((1, 0, 0))))
    assert combined.rotate((1, 0, 0)) == pytest.approx((0, 0, -1))
    with pytest.raises(TypeError):
        yaw90 * 2
    with pytest.raises(TypeError):
        2 * yaw90


def test_euler_angles_roundtrip():
    roll, pitch, yaw = 20.0, -35.0, 110.0
    q = axis_angle((0, 0, 1), yaw) * axis_angle((0, 1, 0), pitch) * axis_angle((1, 0, 0), roll)
    assert q.to_euler() == pytest.approx((roll, pitch, yaw))
    assert q.to_euler(degrees=False) == pytest.approx(
        (math.radians(roll), math.radians(pitch), math.radians(yaw))
    )
    assert Quaternion().to_euler() == (0, 0, 0)
    assert axis_angle((0, 1, 0), 90).to_euler()[1] == pytest.approx(90)


def test_normalized_has_unit_length_and_non_negative_w():
    q = Quaternion(-2, 0, 0, 2).normalized()
    assert q == pytest.approx((math.sqrt(0.5), 0, 0, -math.sqrt(0.5)))
    assert Quaternion(0, 0, 0, 0).normalized() == Quaternion()


def test_wire_decode_six_bytes_per_sample():
    data = struct.pack("<hhh", 0, 0, 0) + struct.pack("<hhh", 32767, 0, 0)
    data += struct.pack("<hhh", 16384, -16384, 16384)
    first, second, third = decode_orientation(data, 3)
    assert first == (1.0, 0.0, 0.0, 0.0)
    assert second == (0.0, 1.0, 0.0, 0.0)
    x = 16384 / 32767
    assert third == pytest.approx((math.sqrt(1 - 3 * x * x), x, -x, x), abs=1e-15)
    assert all(isinstance(q, Quaternion) for q in (first, second, third))


def test_wire_decode_clamps_w_and_rejects_wrong_lengths():
    # Rounding can push x*x + y*y + z*z just above 1: w is clamped to 0, never NaN.
    over = struct.pack("<hhh", 32767, 32767, 0)
    assert decode_orientation(over, 1)[0].w == 0.0
    assert decode_orientation(b"", 2) == (None, None)
    assert decode_orientation(bytes(6), 2) == (None, None)
    assert decode_orientation(bytes(13), 2) == (None, None)
    assert decode_orientation(b"", 0) == ()


def test_codec_attaches_orientation_per_sample_or_none():
    batch = pb.ImuBatch(
        t_dev_us=1000,
        odr_hz=240,
        samples=[pb.ImuSample(ax=1), pb.ImuSample(ax=2)],
        orientation=orientation_bytes((0, 0, 0), (0, 0, 1)),
    )
    decoded = codec.imu(batch.SerializeToString(), ImuConfig(), DeviceClock(), 1.0)
    assert [s.orientation for s in decoded.samples] == [(1, 0, 0, 0), (0, 0, 0, 1)]
    batch.ClearField("orientation")
    decoded = codec.imu(batch.SerializeToString(), ImuConfig(), DeviceClock(), 1.0)
    assert [s.orientation for s in decoded.samples] == [None, None]


def test_tare_full_and_heading_only():
    tare = Tare()
    q = axis_angle((0, 0, 1), 40) * axis_angle((0, 1, 0), 25)
    assert tare.apply(q) is q and tare.apply(None) is None
    with pytest.raises(ValueError):
        tare.zero(None)
    tare.zero(q)
    assert tare.apply(q) == pytest.approx((1, 0, 0, 0))
    later = q * axis_angle((1, 0, 0), 30)  # 30 degrees about the ring's own X axis
    assert tare.apply(later) == pytest.approx(axis_angle((1, 0, 0), 30))
    assert tare.apply(None) is None
    tare.zero(q, heading_only=True)
    roll, pitch, yaw = tare.apply(q).to_euler()
    assert (roll, pitch, yaw) == pytest.approx((0, 25, 0), abs=1e-9)
    turned = axis_angle((0, 0, 1), 15) * q
    assert tare.apply(turned).to_euler() == pytest.approx((0, 25, 15), abs=1e-9)
    tare.clear()
    assert tare.reference is None and tare.apply(q) is q


async def test_stream_enables_orientation_and_zero_is_sdk_side_only():
    t = FakeTransport()
    raw_listener = []
    callback_samples = []

    async def emit(seq, *xyz):
        await t.emit(
            "imu",
            pb.ImuBatch(
                t_dev_us=1000000 + 4167 * seq,
                odr_hz=240,
                seq=seq,
                samples=[pb.ImuSample(ax=seq) for _ in xyz],
                orientation=orientation_bytes(*xyz),
            ),
        )

    async with Ring.connect(transport=t, reconnect=None) as ring:
        ring._decoded_listeners.add(lambda ch, v: ch == "imu" and raw_listener.append(v))
        async with ring.stream_imu(orientation=True) as imu:
            imu.on_sample(callback_samples.append)
            assert t.commands[1].set_imu_config.orientation
            assert ring._status.imu_config.orientation and imu.config.orientation
            with pytest.raises(RingError, match="No orientation sample"):
                imu.zero()
            half = math.sin(math.radians(45))  # 90 degrees about Z
            await emit(0, (0, 0, half))
            first = await asyncio.wait_for(anext(imu.batches()), 1)
            assert first.samples[0].orientation == pytest.approx((half, 0, 0, half), abs=1e-4)
            assert imu.latest() is first.samples[0]
            reference = imu.zero()
            assert reference == first.samples[0].orientation
            commands = len(t.commands)
            await emit(1, (0, 0, half), (0, 0, 1))
            second = await asyncio.wait_for(anext(imu.batches()), 1)
            assert second.samples[0].orientation == pytest.approx((1, 0, 0, 0), abs=1e-4)
            # 180 degrees about Z relative to 90 degrees about Z leaves 90.
            assert second.samples[1].orientation == pytest.approx((half, 0, 0, half), abs=1e-4)
            assert imu.latest() is second.samples[1] is callback_samples[-1]
            assert len(t.commands) == commands  # Nothing was sent to the ring.
            # Other consumers (recorder, Hub) still see what the device reported.
            assert raw_listener[1].samples[1].orientation == pytest.approx((0, 0, 0, 1), abs=1e-4)
            imu.clear_zero()
            await emit(2, (0, 0, 1))
            third = await asyncio.wait_for(anext(imu.batches()), 1)
            assert third.samples[0].orientation == pytest.approx((0, 0, 0, 1), abs=1e-4)
            # Heading-only zero keeps gravity alignment.
            imu.zero(heading_only=True)
            await emit(3, (0, 0, 1))
            fourth = await asyncio.wait_for(anext(imu.batches()), 1)
            assert fourth.samples[0].orientation.to_euler()[2] == pytest.approx(0, abs=0.01)


async def test_zero_without_orientation_stream_explains_itself():
    t = FakeTransport()
    async with Ring.connect(transport=t, reconnect=None) as ring:
        async with ring.stream_imu() as imu:
            await t.emit("imu", pb.ImuBatch(t_dev_us=1, odr_hz=240, samples=[pb.ImuSample()]))
            await asyncio.wait_for(anext(imu.batches()), 1)
            with pytest.raises(RingError, match="orientation=True"):
                imu.zero()
