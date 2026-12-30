"""Session recording (JSONL or binary) and the readers used for replay."""

import time

from .._version import __version__
from ..codec import json_value
from .binary import BinaryWriter
from .jsonl import JsonlWriter, rows

__all__ = ["Recorder"]


class Recorder:
    """Record incoming traffic and caller-supplied external channels.

    Create it with ``ring.record(path, fmt)`` and use it as an (async) context
    manager. Orientation is recorded as the device reported it; ``zero()`` on a
    stream does not change what is written.
    """

    def __init__(self, ring, path, fmt="jsonl", *, channels=None):
        if fmt not in ("jsonl", "bin"):
            raise ValueError("fmt must be jsonl or bin")
        self.ring, self.path, self.fmt = ring, path, fmt
        self.channels = None if channels is None else frozenset(channels)
        if self.channels is not None:
            if not self.channels or self.channels - {"imu", "touch", "status", "log", "event"}:
                raise ValueError("Select imu, touch, status, log or event channels")
            # Configuration changes are required to decode raw IMU frames correctly.
            self.channels |= {"status"}
        self.sample_count = 0
        self.writer = None
        self.raw_packets = {}

    async def __aenter__(self):
        await self.ring.status()
        await self.ring.ensure_clock()
        header = {
            "sdk": __version__,
            "proto": self.ring.info.proto_version,
            "fmt": self.fmt,
            "info": json_value(self.ring.info),
            "status": json_value(self.ring._status),
            "t0_host": time.time(),
            "clock": getattr(self.ring.transport, "source_clock", self.ring.clock.snapshot()),
            "wall_delta_s": self.ring.clock.wall_delta,
        }
        if self.channels is not None:
            header["channels"] = sorted(self.channels)
        self.writer = (JsonlWriter if self.fmt == "jsonl" else BinaryWriter)(self.path, header)
        self.ring._decoded_listeners.add(self._decoded)
        if self.fmt == "bin":
            self.ring._raw_listeners.add(self._raw)
        return self

    def _decoded(self, channel, value):
        if channel == "clock_sync":
            payload = json_value(value)
            t = payload["calibrated_mono"] + payload["wall_delta_s"]
            payload.pop("ch", None)
            payload.pop("t_host", None)
            if self.fmt == "bin":
                self.writer.external(channel, t, payload)
            else:
                self.writer.write(dict(ch=channel, t_host=t, **payload))
            return
        if self.channels is not None and channel not in self.channels:
            return
        if channel == "imu":
            self.sample_count += len(value.samples)
        if self.fmt == "bin":
            packet = self.raw_packets.pop(channel, None)
            if packet is not None:
                self.writer.packet(
                    channel,
                    packet.data,
                    getattr(value, "t_host", packet.arrival + self.ring.clock.wall_delta),
                    [s.t_host for s in value.samples] if channel == "imu" else (),
                    t_arrival_mono=packet.arrival,
                    t_arrival_host=packet.arrival + self.ring.clock.wall_delta,
                    calibration_id=getattr(value, "calibration_id", 0),
                )
            elif channel in ("imu", "touch", "status"):
                for row in rows(channel, value):
                    self.writer.external(channel, row.get("t_host", time.time()), row)
            return
        if channel not in ("imu", "touch", "status", "log"):
            return
        for row in rows(channel, value):
            row.setdefault("t_host", time.time())
            self.writer.write(row)

    def _raw(self, packet):
        if self.channels is not None and packet.channel not in self.channels:
            return
        if isinstance(packet.data, bytes) and packet.channel in ("imu", "touch", "status", "event"):
            if packet.channel in ("imu", "touch", "status"):
                self.raw_packets[packet.channel] = packet
            else:
                self.writer.packet(
                    packet.channel, packet.data, packet.arrival + self.ring.clock.wall_delta
                )

    def external(self, channel, data):
        """Append a custom JSON object, stamped with host time."""
        if channel in ("hdr", "imu", "touch", "status", "event", "log", "clock_sync"):
            raise ValueError("External channel name collides with a reserved channel")
        if not isinstance(data, dict):
            raise ValueError("External payload must be a JSON object")
        t = data.get("t_host", time.time())
        payload = {**data, "ch": channel, "t_host": t}
        if self.fmt == "jsonl":
            self.writer.write(payload)
        else:
            self.writer.external(channel, t, payload)

    async def __aexit__(self, *args):
        self.ring._decoded_listeners.discard(self._decoded)
        self.ring._raw_listeners.discard(self._raw)
        self.writer.close()
