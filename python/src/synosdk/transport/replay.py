"""Deterministic replay of a recording file as a transport."""

import asyncio
import time
from datetime import timedelta

from .. import codec
from ..recording.reader import info_from_dict, read_frames, status_from_dict
from ..types import Battery, DeviceStatus, ImuConfig, LinkParams, StreamProfile
from .base import Packet, Transport


class ReplayTransport(Transport):
    """Replay a recording. ``speed=None`` is full speed; a positive value scales time."""

    writable = False
    clock_sync_forbidden = True

    def __init__(self, path, speed=None):
        if speed is not None and speed <= 0:
            raise ValueError("Replay speed must be positive or None")
        self.path, self.speed = path, speed
        self.address = f"replay:{path}"
        self.subscribed = set()
        self.started = asyncio.Event()
        self.commands = asyncio.Queue()
        self.running = False
        self.closed = False

    async def connect(self):
        self.frames = iter(read_frames(self.path))
        header = next(self.frames)
        if not isinstance(header, dict) or "hdr" not in header:
            raise ValueError("Recording must begin with a header")
        header = header["hdr"]
        self.source_clock = header.get("clock", {})
        self.info = info_from_dict(header["info"])
        self.status = (
            status_from_dict(header["status"])
            if "status" in header
            else DeviceStatus(
                Battery(), timedelta(), False, ImuConfig(), StreamProfile.IDLE, LinkParams()
            )
        )
        self.t0 = header["t0_host"]
        self.closed = False

    async def disconnect(self):
        self.closed = True
        self.started.set()
        self.commands.put_nowait(None)

    async def read(self, channel):
        return self.info if channel == "info" else self.status

    async def subscribe(self, channel):
        self.subscribed.add(channel)
        if channel == "touch":
            self.started.set()

    async def unsubscribe(self, channel):
        self.subscribed.discard(channel)

    async def write(self, data):
        name, values, replies = codec.replay_command(data, self.status)
        if name == "start_stream":
            self.running = True
            self.started.set()
        if name == "stop_stream":
            self.running = False
        for reply in replies:
            self.commands.put_nowait(Packet("event", reply, time.monotonic()))

    async def packets(self):
        origin = time.monotonic()
        pending = None
        while not self.closed:
            while not self.commands.empty():
                packet = self.commands.get_nowait()
                if packet is None:
                    return
                yield packet
            if not self.started.is_set():
                packet = await self.commands.get()
                if packet is None:
                    return
                yield packet
                continue
            if pending is None:
                try:
                    pending = next(self.frames)
                except StopIteration:
                    return
            channel, value, t_host = pending
            delay = (
                max(0, (t_host - self.t0) / self.speed - (time.monotonic() - origin))
                if self.speed
                else 0
            )
            if delay:
                try:
                    packet = await asyncio.wait_for(self.commands.get(), delay)
                    if packet is None:
                        return
                    yield packet
                    continue
                except asyncio.TimeoutError:
                    pass
            pending = None
            if channel == "status" and not isinstance(value, bytes):
                self.status = value
            if channel == "clock_sync":
                self.source_clock = value
            if (channel in self.subscribed or channel == "clock_sync") and (
                channel != "imu" or self.running
            ):
                # Decoded recordings keep their original t_host exactly.
                yield Packet(channel, value, time.monotonic())
            await asyncio.sleep(0)
