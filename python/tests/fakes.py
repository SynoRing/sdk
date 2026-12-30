"""In-memory stand-ins for a ring, shared by the tests."""

import asyncio
import struct
import time

from synosdk._proto import synoring_pb2 as pb
from synosdk.protocol import PROTO_VERSION
from synosdk.transport.base import Packet, Transport

SERIAL = "0123456789ABCDEF"


def orientation_bytes(*quaternions):
    """Wire encoding of ImuBatch.orientation for (x, y, z) components."""
    return b"".join(struct.pack("<hhh", *(round(v * 32767) for v in xyz)) for xyz in quaternions)


class FakeTransport(Transport):
    """A ring that acknowledges every command and emits what the test asks for."""

    address = "test"

    def __init__(self):
        self.queue = asyncio.Queue()
        self.commands = []
        self.ignore = False
        self.error = 0
        self.protocol = PROTO_VERSION
        self.serial = SERIAL
        self.orientation = True
        self.qvar = False
        self.subs = set()
        self.ingress_overflow = 0

    async def connect(self):
        self.queue = asyncio.Queue()

    async def disconnect(self):
        await self.queue.put(None)

    async def read(self, channel):
        if channel == "info":
            return pb.DeviceInfo(
                proto_version=self.protocol,
                serial=self.serial,
                model="SynoRing",
                name="SynoRing_CDEF",
                caps=pb.Capabilities(
                    odr_hz=[30, 60, 120, 240, 480, 960],
                    accel_fs_g=[2, 4, 8, 16],
                    gyro_fs_dps=[250, 500, 1000, 2000],
                    batch_min=1,
                    batch_max=12,
                    profiles=[0, 1, 2, 3, 4],
                    orientation=self.orientation,
                    orientation_max_hz=480 if self.orientation else 0,
                    qvar=self.qvar,
                ),
            ).SerializeToString()
        return pb.DeviceStatus(
            odr_hz=240, accel_fs_g=4, gyro_fs_dps=2000, batch_size=2
        ).SerializeToString()

    async def subscribe(self, channel):
        self.subs.add(channel)

    async def unsubscribe(self, channel):
        self.subs.discard(channel)

    async def write(self, data):
        cmd = pb.Command.FromString(data)
        self.commands.append(cmd)
        if self.ignore:
            return
        name = cmd.WhichOneof("cmd")
        if name == "get_device_time":
            await self.emit(
                "event", pb.Event(time_reply=pb.TimeReply(req_id=cmd.req_id, t_dev_us=1000000))
            )
        if name == "set_stream_profile":
            await self.emit(
                "event",
                pb.Event(
                    profile_applied=pb.ProfileApplied(
                        req_id=cmd.req_id,
                        profile=cmd.set_stream_profile.profile,
                        ci_actual=6,
                        phy_actual=2,
                    )
                ),
            )
        await self.emit(
            "event", pb.Event(ack=pb.Ack(req_id=cmd.req_id, status=self.error, detail="test"))
        )

    async def emit(self, channel, obj):
        await self.queue.put(Packet(channel, obj.SerializeToString(), time.monotonic()))

    async def packets(self):
        while (packet := await self.queue.get()) is not None:
            yield packet

    def names(self):
        """Names of the commands received so far."""
        return [c.WhichOneof("cmd") for c in self.commands]


class TimedDevice(FakeTransport):
    """A ring with a boot identity and a running device clock."""

    clock_sync_supported = True
    boot = 1

    async def read(self, channel):
        cls = pb.DeviceInfo if channel == "info" else pb.DeviceStatus
        value = cls.FromString(await super().read(channel))
        value.boot_id = self.boot
        return value.SerializeToString()

    async def write(self, data):
        cmd = pb.Command.FromString(data)
        if cmd.WhichOneof("cmd") != "get_device_time":
            return await super().write(data)
        self.commands.append(cmd)
        dev = round((time.monotonic() + 100) * 1e6)
        await self.emit(
            "event",
            pb.Event(
                time_reply=pb.TimeReply(
                    req_id=cmd.req_id, t_dev_us=dev, t_dev_tx_us=dev, boot_id=self.boot
                )
            ),
        )
        await self.emit("event", pb.Event(ack=pb.Ack(req_id=cmd.req_id)))


async def wait_until(predicate, timeout=2):
    async def poll():
        while not predicate():
            await asyncio.sleep(0.001)

    await asyncio.wait_for(poll(), timeout)
