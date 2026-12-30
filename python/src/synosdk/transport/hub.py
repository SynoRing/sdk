"""Use the Ring API through a Hub (needs ``pip install synosdk[hub]``)."""

import asyncio
import json
import time

from .. import codec
from ..errors import RingBusy, RingCommandError, RingError, Unsupported
from ..recording.reader import (
    info_from_dict,
    sample_from_row,
    status_from_dict,
    timing,
    touch_from_row,
)
from ..types import ImuBatch
from .base import Packet, Transport


def _websockets_connect():
    try:
        from websockets.asyncio.client import connect
    except ImportError as exc:
        raise RingError("The Hub needs the 'websockets' package: pip install synosdk[hub]") from exc
    return connect


class HubTransport(Transport):
    """WebSocket transport to a running Hub."""

    clock_sync_forbidden = True

    def __init__(self, url="ws://127.0.0.1:8765"):
        self.url = url.removesuffix("/stream").rstrip("/")
        self.address = self.url
        self.lock = asyncio.Lock()
        self.subscribed = set()

    async def connect(self):
        connect = _websockets_connect()
        self.ws = await connect(self.url + "/stream")
        header = json.loads(await self.ws.recv())["hdr"]
        self.info = info_from_dict(header["info"])
        self.status = status_from_dict(header["status"])
        self.source_clock = header.get("clock", {})
        self.consumer = header["consumer"]
        self.control = await connect(self.url + "/control")
        self.queue = asyncio.Queue(512)
        self.reader = asyncio.create_task(self._reader())

    async def disconnect(self):
        if hasattr(self, "reader"):
            self.reader.cancel()
            await asyncio.gather(self.reader, return_exceptions=True)
            await self.ws.close()
            await self.control.close()

    async def _request(self, req_id, method, args):
        async with self.lock:
            await self.control.send(
                json.dumps(
                    {"id": req_id, "consumer": self.consumer, "method": method, "args": args}
                )
            )
            while True:
                result = json.loads(await self.control.recv())
                if result.get("id") == req_id:
                    break
        if result.get("error"):
            if result["error"] == "RingBusy":
                raise RingBusy(result["detail"])
            if result["error"] == "Unsupported":
                raise Unsupported(result["detail"])
            raise RingCommandError(result.get("status", 1), result["detail"])
        return result["result"]

    async def read(self, channel):
        if channel == "info":
            return self.info
        self.status = status_from_dict(await self._request(0, "read_status", {}))
        return self.status

    async def write(self, data):
        req_id, method, args = codec.command_values(data)
        result = await self._request(req_id, method, args)
        for response in codec.hub_replies(req_id, method, result):
            await self.queue.put(Packet("event", response, time.monotonic()))

    async def subscribe(self, channel):
        self.subscribed.add(channel)

    async def unsubscribe(self, channel):
        self.subscribed.discard(channel)

    async def _reader(self):
        samples = []
        metadata = {}
        try:
            async for text in self.ws:
                row = json.loads(text)
                channel = row.get("ch")
                if channel == "imu":
                    if "seq" in row:
                        metadata, samples = row, []
                    samples.append(sample_from_row(row))
                    if len(samples) < metadata.get("batch_samples", 1):
                        continue
                    first = samples[0]
                    value = ImuBatch(
                        first.t_dev_us,
                        first.t_host,
                        metadata["seq"],
                        metadata["odr_hz"],
                        metadata["boundary"],
                        tuple(samples),
                        **timing(metadata),
                    )
                elif channel == "touch":
                    value = touch_from_row(row)
                elif channel == "status":
                    value = status_from_dict(row)
                    self.status = value
                elif channel == "clock_sync":
                    self.source_clock = row
                    value = row
                else:
                    continue
                if channel in self.subscribed or channel == "clock_sync":
                    await self.queue.put(Packet(channel, value, time.monotonic()))
        finally:
            if self.queue.full():
                self.queue.get_nowait()
            self.queue.put_nowait(None)

    async def packets(self):
        while (packet := await self.queue.get()) is not None:
            yield packet
