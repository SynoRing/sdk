"""Hub: WebSocket stream and control endpoints for several consumers."""

import asyncio
import json
import time
import uuid
from contextlib import suppress

from .. import codec
from .._version import __version__
from ..errors import RingError, Unsupported
from ..recording.jsonl import rows
from ..types import ImuConfig, StreamProfile, TouchConfig
from .arbiter import Arbiter


def _websockets_serve():
    try:
        from websockets.asyncio.server import serve
    except ImportError as exc:
        raise RingError("The Hub needs the 'websockets' package: pip install synosdk[hub]") from exc
    return serve


class Hub:
    """Own one ring and fan decoded traffic out to WebSocket consumers.

    A ring accepts a single BLE connection; the Hub lets several programs
    (other processes, other languages, a browser) share it. Use as an async
    context manager around a connected ``synosdk.aio.Ring``.
    """

    def __init__(self, ring, host="127.0.0.1", port=8765, sinks=()):
        self.ring, self.host, self.port = ring, host, port
        self.sinks = list(sinks)
        self.clients = {}
        self.arbiter = Arbiter()
        self.lock = asyncio.Lock()
        self.stream = None
        self.drain = None
        self.touch_task = None
        self.applied = None

    def _publish(self, channel, value):
        if channel not in ("imu", "touch", "status", "log", "connection", "clock_sync"):
            return
        for row in rows(channel, value):
            row.setdefault("t_host", time.time())
            text = json.dumps(row, ensure_ascii=False)
            for _, queue in self.clients.values():
                if queue.full():
                    # Disconnect a slow consumer rather than silently claim lossless delivery.
                    queue.get_nowait()
                    queue.put_nowait(None)
                else:
                    queue.put_nowait(text)
            for sink in self.sinks:
                sink.write(row)

    async def __aenter__(self):
        serve = _websockets_serve()
        self.server = await serve(self._handle, self.host, self.port)
        self.ring._decoded_listeners.add(self._publish)
        self.port = self.server.sockets[0].getsockname()[1]

        async def touches():
            async for _ in self.ring.touch():
                pass

        self.touch_task = asyncio.create_task(touches())
        return self

    async def __aexit__(self, *args):
        self.ring._decoded_listeners.discard(self._publish)
        self.server.close()
        await self.server.wait_closed()
        if self.touch_task:
            self.touch_task.cancel()
            with suppress(asyncio.CancelledError):
                await self.touch_task
        await self._stop()
        for sink in self.sinks:
            sink.close()

    async def _stop(self):
        self.applied = None
        if self.drain:
            self.drain.cancel()
            with suppress(asyncio.CancelledError):
                await self.drain
            self.drain = None
        if self.stream:
            await self.stream.__aexit__(None, None, None)
            self.stream = None

    async def _apply(self):
        effective = self.arbiter.effective
        config = next(iter(self.arbiter.configs.values()), ImuConfig())
        orientation = self.arbiter.orientation
        desired = (effective, config.odr_hz, config.accel_fs_g, config.gyro_fs_dps, orientation)
        if self.applied == desired:
            return
        if effective == StreamProfile.IDLE:
            await self._stop()
            return
        if self.stream is None:
            self.stream = self.ring.stream_imu(effective.name.lower())
            await self.stream.__aenter__()

            async def drain():
                async for _ in self.stream.batches():
                    pass

            self.drain = asyncio.create_task(drain())
        else:
            await self.ring.set_profile(effective)
        await self.ring.set_imu_config(
            config.odr_hz,
            config.accel_fs_g,
            config.gyro_fs_dps,
            2 if effective == StreamProfile.REALTIME else 12,
            orientation,
        )
        self.applied = desired

    async def _handle(self, ws):
        path = ws.request.path.split("?", 1)[0]
        if path == "/stream":
            key = uuid.uuid4().hex
            queue = asyncio.Queue(256)
            self.clients[key] = (ws, queue)
            await ws.send(
                json.dumps(
                    {
                        "hdr": {
                            "sdk": __version__,
                            "proto": self.ring.info.proto_version,
                            "fmt": "jsonl",
                            "info": codec.json_value(self.ring.info),
                            "status": codec.json_value(await self.ring.status()),
                            "t0_host": time.time(),
                            "clock": self.ring.clock.snapshot(),
                            "consumer": key,
                        }
                    }
                )
            )

            async def send():
                while True:
                    row = await queue.get()
                    if row is None:
                        await ws.close(code=1013, reason="Consumer fell behind")
                        return
                    await ws.send(row)

            sender = asyncio.create_task(send())
            try:
                await ws.wait_closed()
            finally:
                sender.cancel()
                with suppress(asyncio.CancelledError):
                    await sender
                self.clients.pop(key, None)
                async with self.lock:
                    self.arbiter.release(key)
                    with suppress(Exception):
                        await self._apply()
        elif path == "/control":
            async for text in ws:
                request = {}
                try:
                    request = json.loads(text)
                    if not isinstance(request, dict):
                        request = {}
                        raise ValueError("Control request must be an object")
                    key = request["consumer"]
                    if key not in self.clients:
                        raise ValueError("Unknown consumer; connect /stream first")
                    async with self.lock:
                        result = await self._control(
                            key, request["method"], request.get("args", {})
                        )
                    response = {"id": request["id"], "result": result}
                except Exception as exc:
                    response = {
                        "id": request.get("id"),
                        "error": type(exc).__name__,
                        "detail": str(exc),
                        "status": getattr(exc, "status", 1),
                    }
                await ws.send(json.dumps(response))
        else:
            await ws.close(code=1008, reason="Use /stream or /control")

    async def _control(self, key, method, args):
        if method == "read_status":
            return codec.json_value(await self.ring.status())
        if method == "set_stream_profile":
            profile = StreamProfile(args["profile"])
            if profile not in (StreamProfile.IDLE, StreamProfile.REALTIME, StreamProfile.RECORD):
                raise ValueError("Hub consumers support idle/realtime/record profiles")
            self.arbiter.profile(key, profile)
            await self._apply()
            return {
                "profile": int(self.arbiter.effective),
                "link": codec.json_value(self.ring._status.link),
            }
        if method == "set_imu_config":
            config = ImuConfig(**args)
            if config.orientation and not self.ring.info.capabilities.orientation:
                raise Unsupported("This ring's firmware does not provide orientation output.")
            self.arbiter.configure(key, config)
            await self._apply()
        elif method == "start_stream":
            if key not in self.arbiter.profiles:
                self.arbiter.profile(key, StreamProfile.REALTIME)
            await self._apply()
        elif method == "stop_stream":
            self.arbiter.release(key)
            await self._apply()
        elif method == "set_device_name":
            await self.ring.set_name(args["name"])
        elif method == "set_touch_config":
            return codec.json_value(await self.ring.set_touch_config(TouchConfig(**args)))
        elif method == "recalibrate_touch":
            await self.ring.recalibrate_touch()
        elif method == "get_device_status":
            await self.ring.status()
        elif method == "get_device_time":
            reply, _, _ = await self.ring._command(method, reply="time_reply")
            return {"t_dev_us": reply.t_dev_us}
        else:
            raise ValueError(f"Unsupported Hub control method: {method}")
        return {}
