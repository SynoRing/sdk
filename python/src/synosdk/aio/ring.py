"""Async ring session: connection, commands, explicit streams and reconnection."""

import asyncio
import logging
import time
import warnings
from contextlib import aclosing, suppress
from dataclasses import asdict, replace

from .. import codec
from ..clock import DeviceClock
from ..errors import (
    ProtocolMismatch,
    RingBusy,
    RingCommandError,
    RingDisconnected,
    RingError,
    RingIdentityChanged,
    RingTimeoutError,
    Unsupported,
)
from ..orientation import Tare
from ..protocol import check_protocol_version
from ..stats import Statistics, Subscription
from ..transport import BleTransport
from ..types import (
    Connected,
    CustomProfile,
    Disconnected,
    ImuConfig,
    LinkParams,
    Reconnecting,
    ReconnectPolicy,
    StreamProfile,
    TouchConfig,
    TouchEvent,
)
from .ota import Ota
from .power import Power

log = logging.getLogger(__name__)
_DEFAULT_RECONNECT = ReconnectPolicy()
_NO_ORIENTATION = (
    "This ring's firmware does not provide orientation output "
    "(info.capabilities.orientation is false)."
)
#: First protocol version (wire value of 0.1.1) with per-electrode touch tuning.
_ELECTRODE_TUNING_PROTO = 101


class _Connection:
    def __init__(self, ring):
        self.ring = ring

    async def __aenter__(self):
        await self.ring._open()
        return self.ring

    async def __aexit__(self, *args):
        await self.ring.close()

    def __await__(self):
        return self.__aenter__().__await__()


class CallbackHandle:
    """Returned by ``on_touch``; ``close()`` stops the callback."""

    def __init__(self, task):
        self._task = task

    @property
    def active(self):
        return not self._task.done()

    def close(self):
        self._task.cancel()


class _NoQueue:
    """Stand-in subscription for a stream opened with ``maxsize=0``."""

    dropped = 0
    transform = None

    async def put(self, value):
        pass

    def close(self, error=None):
        pass


class ImuStream:
    """One explicit IMU stream: started on enter, stopped on exit.

    Consume it by iterating :meth:`samples` or :meth:`batches` (bounded queue;
    overflow is counted in ``stats().queue_overflow``, never silent), by
    polling :meth:`latest`, or with callbacks.
    """

    def __init__(self, ring, profile, orientation, maxsize, on_overflow, idle_on_exit=True):
        self.ring, self.profile = ring, profile
        self.idle_on_exit = idle_on_exit
        self.sub = Subscription(maxsize, on_overflow) if maxsize else _NoQueue()
        self.sub.transform = self._view
        self.sample_callbacks, self.batch_callbacks = [], []
        self.measurement = Statistics()
        self.firmware_drops = ring._status.drops if ring._status else 0
        self.config = (
            profile
            if isinstance(profile, ImuConfig)
            else ImuConfig(batch_size=12 if profile == "record" else 2)
        )
        if orientation:
            self.config = replace(self.config, orientation=True)
        self.tare = Tare()
        self.active = False
        self._latest = None
        self._raw_orientation = None
        self._seen = self._shown = None

    async def __aenter__(self):
        if self.ring._stream is not None:
            raise RingBusy("Only one explicit IMU stream may own a Ring connection.")
        if self.config.orientation and not self.ring.info.capabilities.orientation:
            raise Unsupported(_NO_ORIENTATION)
        self.ring._stream = self
        self.ring._add("imu", self.sub)
        try:
            await self.ring.transport.subscribe("imu")
            await self.ring.set_profile(
                "realtime" if isinstance(self.profile, ImuConfig) else self.profile
            )
            await self.ring.set_imu_config(**asdict(self.config))
            await self.ring.start_stream()
            self.active = True
            return self
        except BaseException:
            self.ring._remove("imu", self.sub)
            self.ring._stream = None
            with suppress(Exception):
                await self.ring.transport.unsubscribe("imu")
            raise

    async def __aexit__(self, *args):
        self.active = False
        try:
            if self.ring._ready.is_set():
                await self.ring.stop_stream()
        finally:
            self.ring._remove("imu", self.sub)
            self.sub.close()
            self.ring._stream = None
            # The firmware drops to IDLE by itself once no sensor
            # notification is enabled, so keeping the link also keeps the IMU
            # subscription (no data flows: the stream is stopped).
            if self.idle_on_exit:
                with suppress(Exception):
                    await self.ring.transport.unsubscribe("imu")
                    if not self.ring._subscribers.get("touch"):
                        await self.ring.set_profile("idle")

    def _view(self, batch):
        """The batch as this stream reports it: orientation relative to zero()."""
        if batch is self._seen:
            return self._shown
        shown = batch
        if batch.samples:
            raw = batch.samples[-1].orientation
            if raw is not None:
                self._raw_orientation = raw
            if self.tare.reference is not None:
                shown = replace(
                    batch,
                    samples=tuple(
                        replace(s, orientation=self.tare.apply(s.orientation))
                        for s in batch.samples
                    ),
                )
            self._latest = shown.samples[-1]
        self._seen, self._shown = batch, shown
        return shown

    def _queue(self):
        if isinstance(self.sub, _NoQueue):
            raise RingError(
                "This stream was opened with maxsize=0 (no queue): use latest() or callbacks."
            )
        return self.sub

    def batches(self):
        """Iterate batches. Shares the queue with :meth:`samples`."""
        return self._queue()

    async def samples(self):
        """Iterate samples in physical units."""
        async for batch in self._queue():
            for sample in batch.samples:
                yield sample

    def __aiter__(self):
        return self.samples()

    def latest(self):
        """The most recent sample, or None before the first one. Never waits.

        Meant for control loops that want the current value rather than every
        sample; it is independent of the queue (``maxsize=0`` turns the queue
        off entirely).
        """
        return self._latest

    def zero(self, heading_only=False):
        """Make the current orientation the zero reference (SDK-side only).

        Later samples of this stream report orientation relative to it; with
        ``heading_only=True`` only the yaw is zeroed. Nothing is sent to the
        ring, and recordings keep the orientation as the device reported it.
        Returns the stored reference.
        """
        if self._raw_orientation is None:
            raise RingError(
                "No orientation sample received yet; start the stream with orientation=True "
                "and wait for data before calling zero()."
            )
        return self.tare.zero(self._raw_orientation, heading_only)

    def clear_zero(self):
        """Drop the zero reference; orientation is reported as the device sends it."""
        self.tare.clear()

    def on_sample(self, callback):
        """Add a callback run for every sample on the event-loop thread; keep it short."""
        self.sample_callbacks.append(callback)
        return callback

    def on_batch(self, callback):
        """Add a callback run for every batch on the event-loop thread; keep it short."""
        self.batch_callbacks.append(callback)
        return callback

    def stats(self):
        """Snapshot of loss, queue overflow and latency."""
        stats = self.measurement.snapshot(self.sub.dropped + self.ring.transport.ingress_overflow)
        device_drops = max(0, self.ring._status.drops - self.firmware_drops)
        return replace(stats, drops=max(stats.drops, device_drops))


class Ring:
    """One async device session. Create it with :meth:`connect`."""

    def __init__(self, transport, reconnect=_DEFAULT_RECONNECT, serial=None):
        self.transport, self.reconnect = transport, reconnect
        self.info = None
        self._serial = serial
        self._status = None
        self.clock = DeviceClock()
        self._pending = {}
        self._req_id = 0
        self._subscribers = {}
        self._stream = None
        self._reader = None
        self._restore_task = None
        self._clock_task = None
        self._clock_lock = asyncio.Lock()
        self._closing = False
        self._ready = asyncio.Event()
        self._force_boundary = False
        self._generation = 0
        self._disconnect_reason = None
        self._profile_lock = asyncio.Lock()
        self._subscription_lock = asyncio.Lock()
        self._raw_listeners = set()
        self._decoded_listeners = set()
        self.ota = Ota(self)
        self.power = Power(self)

    @classmethod
    def connect(
        cls,
        *,
        address=None,
        serial=None,
        reconnect=_DEFAULT_RECONNECT,
        transport=None,
        timeout=15,
    ):
        """Connect to a ring: ``async with Ring.connect() as ring`` or ``await`` it.

        Rings are found by their service UUID, never by name. ``address`` or
        ``serial`` selects a specific ring; with neither, the first ring found
        is used. ``transport`` replaces BLE (replay, Hub). ``timeout`` bounds
        discovery and the BLE connection attempt, in seconds.
        """
        return _Connection(
            cls(transport or BleTransport(address, serial, timeout), reconnect, serial)
        )

    @property
    def is_connected(self):
        """Whether the device session is ready."""
        return self._ready.is_set()

    @property
    def rssi_dbm(self):
        """Latest RSSI observed by the host, None when unknown."""
        return self.transport.rssi_dbm

    async def _handshake(self, serial=None):
        await self.transport.connect()
        data = await self.transport.read("info")
        info = (
            data
            if not isinstance(data, bytes)
            else codec.info(data, self.transport.address, getattr(self.transport, "dis", None))
        )
        check_protocol_version(info.proto_version)
        if serial is not None and info.serial != serial:
            raise RingIdentityChanged(f"Expected serial {serial}, got {info.serial}.")
        self.info = info
        data = await self.transport.read("status")
        self._status = codec.status(data) if isinstance(data, bytes) else data
        self.clock.set_boot(self._status.boot_id or info.boot_id)
        await self.transport.subscribe("event")
        await self.transport.subscribe("status")
        for channel in ("imu", "touch"):
            if self._subscribers.get(channel):
                await self.transport.subscribe(channel)
        self._ready.set()
        self._generation += 1

    async def _open(self):
        try:
            await self._handshake(self._serial)
            self._reader = asyncio.create_task(self._receive(), name="synosdk-receive")
            await self.ensure_clock(force=True)
            self._clock_task = asyncio.create_task(self._clock_loop(), name="synosdk-clock")
            await self._publish("connection", Connected(self.info.serial))
        except BaseException:
            await self.close()
            raise

    async def close(self):
        """Stop streaming, fail pending commands and release the connection."""
        if self._closing:
            return
        self._closing = True
        if self._clock_task:
            self._clock_task.cancel()
            await asyncio.gather(self._clock_task, return_exceptions=True)
        if self._stream:
            with suppress(Exception):
                await self._stream.__aexit__(None, None, None)
        self._ready.clear()
        self._fail_pending(RingDisconnected("Ring session closed."))
        if self._restore_task:
            self._restore_task.cancel()
            await asyncio.gather(self._restore_task, return_exceptions=True)
        if self._reader:
            self._reader.cancel()
            with suppress(asyncio.CancelledError):
                await self._reader
        await self.transport.disconnect()
        for subs in list(self._subscribers.values()):
            for sub in tuple(subs):
                sub.close()

    def _fail_pending(self, error):
        for future in self._pending.values():
            if not future.done():
                future.set_exception(error)

    async def _receive(self):
        fatal = None
        while not self._closing:
            try:
                async for packet in self.transport.packets():
                    await self._packet(packet)
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                log.warning("Transport receive failed: %s", exc)
            self._ready.clear()
            reason = self._disconnect_reason or "LINK_LOST"
            self._fail_pending(
                RingDisconnected(f"Disconnected ({reason}); command was not retried.")
            )
            await self._publish("connection", Disconnected(reason))
            if (
                self._closing
                or self._disconnect_reason
                or self.reconnect is None
                or not self.transport.writable
            ):
                break
            attempt = 0
            while not self._closing:
                attempt += 1
                if (
                    self.reconnect.max_attempts is not None
                    and attempt > self.reconnect.max_attempts
                ):
                    fatal = RingDisconnected(
                        "Reconnect attempts exhausted; scan and connect again."
                    )
                    break
                await self._publish("connection", Reconnecting(attempt))
                await asyncio.sleep(
                    min(
                        self.reconnect.max_backoff_s,
                        self.reconnect.initial_backoff_s * 2 ** min(attempt - 1, 20),
                    )
                )
                try:
                    await self.transport.disconnect()
                    await self._handshake(self.info.serial)
                    self._force_boundary = True

                    # The normal receiver must run while restoration waits for Acks.
                    async def restore_and_announce():
                        try:
                            await self.ensure_clock(force=True)
                            await self._restore()
                            await self._publish("connection", Connected(self.info.serial))
                        except asyncio.CancelledError:
                            raise
                        except Exception:
                            log.exception("Stream restoration failed")
                            await self.transport.disconnect()

                    self._restore_task = asyncio.create_task(restore_and_announce())
                    break
                except (RingIdentityChanged, ProtocolMismatch) as exc:
                    fatal = exc
                    await self.transport.disconnect()
                    break
                except asyncio.CancelledError:
                    raise
                except Exception as exc:
                    self._ready.clear()
                    log.warning("Reconnect %s failed: %s", attempt, exc)
            if fatal:
                break
        self._ready.clear()
        for subs in self._subscribers.values():
            for sub in tuple(subs):
                sub.close(
                    fatal
                    if fatal
                    else (
                        None
                        if not self.transport.writable
                        else RingDisconnected("Connection ended.")
                    )
                )

    async def _restore(self):
        if self._stream and self._stream.active:
            await self.set_profile(
                "realtime" if isinstance(self._stream.profile, ImuConfig) else self._stream.profile
            )
            await self.set_imu_config(**asdict(self._stream.config))
            await self.start_stream()

    async def _packet(self, packet):
        channel, data = packet.channel, packet.data
        for listener in tuple(self._raw_listeners):
            listener(packet)
        if isinstance(data, bytes):
            if channel == "event":
                kind, value = codec.event(data)
                if kind in ("ack", "time_reply", "profile_applied"):
                    future = self._pending.get((kind, value.req_id))
                    if future and not future.done():
                        future.set_result((value, packet.arrival))
                    else:
                        log.debug("Late or unknown %s req_id=%s", kind, value.req_id)
                if kind == "log":
                    logging.getLogger("synosdk.device").log(
                        (10, 20, 30, 40)[min(value.level, 3)], value.text
                    )
                    await self._publish("log", value)
                return
            if channel == "status":
                data = codec.status(data)
            elif channel == "imu":
                data = codec.imu(
                    data,
                    self._status.imu_config,
                    self.clock,
                    packet.arrival,
                    self._force_boundary,
                    qvar=self.info.capabilities.qvar,
                )
                self._force_boundary = False
            elif channel == "touch":
                data = codec.touch(data, self.clock, packet.arrival)
        if channel == "status":
            if not self.clock.set_boot(data.boot_id):
                return
            self._status = data
        if data is None:
            return
        if channel == "imu" and self._stream:
            stream = self._stream
            stream.measurement.add(data, packet.arrival + self.clock.wall_delta)
            shown = stream._view(data)
            for cb in stream.batch_callbacks:
                try:
                    cb(shown)
                except Exception:
                    log.exception("Batch callback failed")
            for sample in shown.samples:
                for cb in stream.sample_callbacks:
                    try:
                        cb(sample)
                    except Exception:
                        log.exception("Sample callback failed")
        await self._publish(channel, data)

    def _add(self, channel, sub):
        self._subscribers.setdefault(channel, set()).add(sub)

    def _remove(self, channel, sub):
        self._subscribers.get(channel, set()).discard(sub)

    async def _publish(self, channel, data):
        for listener in tuple(self._decoded_listeners):
            listener(channel, data)
        for sub in tuple(self._subscribers.get(channel, ())):
            await sub.put(data)

    def record(self, path, fmt="jsonl", *, channels=None):
        """Record incoming traffic to a new file; ``fmt`` is ``jsonl`` or ``bin``.

        ``channels`` selects among imu, touch, status, log and event (None
        records everything). IMU selections keep the status metadata needed to
        decode binary frames. Existing files are never overwritten. Recording
        does not start IMU streaming by itself.
        """
        from ..recording import Recorder

        return Recorder(self, path, fmt, channels=channels)

    async def _iterate(self, channel, maxsize=64, on_overflow="drop_oldest"):
        sub = Subscription(maxsize, on_overflow)
        self._add(channel, sub)
        try:
            if channel in ("imu", "touch"):
                async with self._subscription_lock:
                    await self.transport.subscribe(channel)
            if channel == "connection" and self._ready.is_set():
                await sub.put(Connected(self.info.serial))
            async for value in sub:
                yield value
        finally:
            self._remove(channel, sub)
            sub.close()
            if channel in ("imu", "touch") and not self._subscribers.get(channel):
                async with self._subscription_lock:
                    with suppress(Exception):
                        await self.transport.unsubscribe(channel)

    def connection_events(self):
        """Iterate Connected, Disconnected and Reconnecting events."""
        return self._iterate("connection")

    def status_updates(self):
        """Iterate status notifications."""
        return self._iterate("status")

    def touch(self, maxsize=64, on_overflow="drop_oldest"):
        """Iterate touch frames. Touch needs no start command."""
        return self._iterate("touch", maxsize, on_overflow)

    def on_touch(self, callback):
        """Call ``callback(frame)`` for every touch frame, on the event-loop thread.

        Keep the callback short. Returns a handle; ``close()`` stops the calls.
        Must be called while the event loop is running.
        """

        async def pump():
            try:
                async for frame in self.touch():
                    try:
                        callback(frame)
                    except Exception:
                        log.exception("Touch callback failed")
            except RingError as exc:
                log.debug("Touch callback stopped: %s", exc)

        return CallbackHandle(asyncio.ensure_future(pump()))

    def _logs(self):
        return self._iterate("log")

    def stream_imu(
        self,
        profile="realtime",
        *,
        orientation=False,
        maxsize=64,
        on_overflow="drop_oldest",
        idle_on_exit=True,
    ):
        """Create an IMU stream context: ``async with ring.stream_imu() as imu``.

        ``profile`` is ``"realtime"`` (small batches, low latency), ``"record"``
        (large batches, device-side buffering) or an :class:`ImuConfig`.
        ``orientation=True`` adds the on-device orientation quaternion to every
        sample and raises :class:`Unsupported` if the firmware lacks it.

        The queue holds ``maxsize`` batches. When the consumer falls behind,
        ``on_overflow="drop_oldest"`` discards the oldest batch and counts it
        in ``stats().queue_overflow``; ``"block"`` applies back-pressure
        instead. ``maxsize=0`` disables the queue for consumers that only use
        ``latest()`` or callbacks.

        On exit the stream stops; with ``idle_on_exit`` (default) the IMU
        notification is unsubscribed and, without a touch subscriber, the ring
        returns to the IDLE profile. IDLE's slow link (~400 ms interval,
        peripheral latency 4) makes the next commands take seconds, so callers
        that restart streams often can pass False: the stream stops but the
        subscription and current link stay.
        """
        return ImuStream(self, profile, orientation, maxsize, on_overflow, idle_on_exit)

    async def status(self):
        """Read the current status from the device."""
        data = await self.transport.read("status")
        self._status = codec.status(data) if isinstance(data, bytes) else data
        self.clock.set_boot(self._status.boot_id)
        return self._status

    def link_timeout(self, minimum=0.0):
        """Seconds a command round trip may take on the current link, at least `minimum`.

        With peripheral latency the ring listens only every (latency + 1)
        connection events when it has nothing to send: IDLE (397.5 ms x 5)
        takes ~2 s just to receive a command. Allow that plus two events for
        the ACK/reply, with 0.5 s of margin.
        """
        link = getattr(self._status, "link", None)
        ci_s = (getattr(link, "conn_interval_ms", 0) or 0) / 1000
        latency = getattr(link, "latency", 0) or 0
        return max(minimum, (latency + 3) * ci_s + 0.5) if ci_s > 0 else minimum

    async def _command(self, name, values=None, reply=None, timeout=2):
        timeout = self.link_timeout(timeout)
        if not self._ready.is_set():
            raise RingDisconnected("Ring is not ready; wait for Connected before issuing commands.")
        self._req_id = (self._req_id + 1) & 0xFFFFFFFF or 1
        req = self._req_id
        kinds = ["ack"] + ([reply] if reply else [])
        futures = [asyncio.get_running_loop().create_future() for _ in kinds]
        for kind, future in zip(kinds, futures):
            self._pending[(kind, req)] = future
        start = time.monotonic()
        try:
            await asyncio.wait_for(self.transport.write(codec.command(req, name, values)), timeout)
            ack, _ = await asyncio.wait_for(
                asyncio.shield(futures[0]), max(0.001, timeout - (time.monotonic() - start))
            )
            if ack.status:
                raise RingCommandError(ack.status, ack.detail)
            if reply:
                value, arrived = await asyncio.wait_for(
                    asyncio.shield(futures[1]), max(0.001, timeout - (time.monotonic() - start))
                )
                return value, start, arrived
        except asyncio.TimeoutError as exc:
            raise RingTimeoutError(
                f"{name} req_id={req} timed out after {timeout}s; check the BLE link."
            ) from exc
        finally:
            for kind, future in zip(kinds, futures):
                self._pending.pop((kind, req), None)
                if not future.done():
                    future.cancel()
                elif not future.cancelled():
                    future.exception()

    async def set_imu_config(
        self, odr_hz=240, accel_fs_g=4, gyro_fs_dps=2000, batch_size=2, orientation=False
    ):
        """Validate against ``info.capabilities`` and apply all IMU settings."""
        caps = self.info.capabilities
        if (
            odr_hz not in caps.odr_hz
            or accel_fs_g not in caps.accel_fs_g
            or gyro_fs_dps not in caps.gyro_fs_dps
            or not caps.batch_size[0] <= batch_size <= caps.batch_size[1]
        ):
            raise ValueError("IMU configuration is outside info.capabilities")
        if orientation and not caps.orientation:
            raise Unsupported(_NO_ORIENTATION)
        if odr_hz / batch_size > 200:
            warnings.warn(
                "Notification rate exceeds 200/s; increase batch_size on Windows.", stacklevel=2
            )
        config = ImuConfig(odr_hz, accel_fs_g, gyro_fs_dps, batch_size, bool(orientation))
        await self._command("set_imu_config", asdict(config))
        self._status = replace(self._status, imu_config=config)
        await self._publish("status", self._status)
        if self._stream:
            self._stream.config = config

    async def set_touch_config(self, config: TouchConfig):
        """Apply touch thresholds and gain; returns the values read back.

        The ring stores the settings before acknowledging, so they survive a
        reboot. A gain change (``sensitivity`` or an electrode's effective
        setting) recalibrates the sensor: keep fingers clear of the touch
        strip until this call completes.

        ``electrode_sensitivity_offset`` and ``electrode_gain_pct`` take six
        values each; an empty one keeps what the ring has. They need a ring
        with protocol 0.1.1 or later: on an older one the call raises
        :class:`Unsupported` before anything is sent. The ring answers
        ``RingCommandError`` with status 4 when ``sensitivity`` plus an offset
        it kept leaves 0..3. From 0.1.1 on the returned config always carries
        both tuples.
        """
        if not isinstance(config, TouchConfig):
            raise TypeError("config must be TouchConfig")
        values = asdict(config)
        offsets = values.pop("electrode_sensitivity_offset")
        gains = values.pop("electrode_gain_pct")
        if (
            any(type(v) is not int for v in values.values())
            or not 0 <= config.noise_floor < config.hold_threshold < config.enter_threshold <= 255
            or not 0 <= config.release_ms <= 250
            or not 0 <= config.sensitivity <= 3
        ):
            raise ValueError(
                "Require 0 <= noise_floor < hold_threshold < enter_threshold <= 255; "
                "release 0..250 ms; sensitivity 0..3"
            )
        if offsets and (
            len(offsets) != 6
            or any(type(v) is not int or not 0 <= config.sensitivity + v <= 3 for v in offsets)
        ):
            raise ValueError(
                "electrode_sensitivity_offset: six integers, each sensitivity + offset within 0..3"
            )
        if gains and (
            len(gains) != 6 or any(type(v) is not int or not 25 <= v <= 400 for v in gains)
        ):
            raise ValueError("electrode_gain_pct: six integers within 25..400")
        if (offsets or gains) and self.info.proto_version < _ELECTRODE_TUNING_PROTO:
            # Such a ring would skip the fields it does not know and still acknowledge.
            raise Unsupported(
                "Per-electrode touch tuning needs a ring with protocol 0.1.1 or later "
                f"(this one speaks {self.info.protocol})."
            )
        await self._command("set_touch_config", asdict(config), timeout=8)
        status = await self.status()
        actual = status.touch_config
        expected = (
            config
            if actual is None
            else replace(
                config,
                electrode_sensitivity_offset=offsets or actual.electrode_sensitivity_offset,
                electrode_gain_pct=gains or actual.electrode_gain_pct,
            )
        )
        if actual != expected:
            raise RingCommandError(1, "Touch configuration readback differs from the request")
        await self._publish("status", status)
        return actual

    async def recalibrate_touch(self):
        """Re-acquire the touch baseline with the current settings; returns them.

        The ring resets its touch controller, which takes a new baseline for
        every electrode. Thresholds and gains are unchanged and nothing is
        stored. Keep the strip untouched until this call returns (a few
        seconds): whatever rests on it becomes the new zero. Use it when the
        idle readings no longer sit near zero.

        Needs a ring with protocol 0.1.1 or later; an older one answers
        ``RingCommandError`` with status 2.
        """
        await self._command("recalibrate_touch", timeout=8)
        status = await self.status()
        await self._publish("status", status)
        return status.touch_config

    async def set_profile(self, profile):
        """Switch the stream profile; returns the link parameters actually negotiated."""
        values = {}
        if isinstance(profile, CustomProfile):
            c = profile
            if (
                not 1 <= c.batch_size <= 12
                or not 6 <= c.ci_min <= c.ci_max <= 3200
                or not 0 <= c.latency <= 499
                or c.ci_max * (c.latency + 1) * 2500 >= 6000000
                or c.phy not in (1, 2)
                or c.on_tx_full not in (0, 1)
                or not 0 <= c.buffer_ms <= 1000
                or not 0 <= c.motion_gate_dps <= 100
            ):
                raise ValueError("Invalid custom profile")
            values["custom"] = asdict(c)
            p = StreamProfile.CUSTOM
        else:
            p = (
                StreamProfile[profile.upper()]
                if isinstance(profile, str)
                else StreamProfile(profile)
            )
        if p not in self.info.capabilities.profiles:
            raise ValueError("Profile is not in info.capabilities")
        values["profile"] = int(p)
        async with self._profile_lock:
            value, _, _ = await self._command("set_stream_profile", values, reply="profile_applied")
        link = LinkParams(value.ci_actual * 1.25, value.latency_actual, value.phy_actual)
        self._status = replace(self._status, profile=p, link=link)
        if self._stream and p in (StreamProfile.REALTIME, StreamProfile.RECORD):
            self._stream.profile = p.name.lower()
        if p == StreamProfile.REALTIME and link.conn_interval_ms >= 30:
            warnings.warn(
                f"Host negotiated {link.conn_interval_ms:g} ms; realtime latency may be higher.",
                stacklevel=2,
            )
        return link

    async def start_stream(self):
        """Start the firmware IMU stream (``stream_imu`` does this for you)."""
        await self._command("start_stream")

    async def stop_stream(self):
        """Stop the firmware IMU stream."""
        await self._command("stop_stream")

    async def set_name(self, name):
        """Persist the advertised name: 1 to 26 bytes of printable UTF-8."""
        if (
            not isinstance(name, str)
            or not name.isprintable()
            or not 1 <= len(name.encode("utf8")) <= 26
        ):
            raise ValueError("Device name must contain 1 to 26 bytes of printable UTF-8")
        await self._command("set_device_name", {"name": name})
        self.info = replace(self.info, name=name)

    async def sync_clock(self):
        """Calibrate the device-to-host clock mapping with eight four-timestamp probes.

        Direct BLE only: timing through a proxy is not the ring-to-host path.
        On failure the previous calibration stays available, with a growing
        uncertainty estimate.
        """
        if getattr(self.transport, "clock_sync_forbidden", False):
            raise ValueError("Clock calibration requires a direct BLE connection")
        async with self._clock_lock:
            self.clock.syncing = True
            probes = []
            try:
                generation = self._generation
                for _ in range(8):
                    try:
                        value, start, end = await self._command(
                            "get_device_time", reply="time_reply"
                        )
                    except RingTimeoutError:
                        if probes:
                            break
                        raise
                    if generation != self._generation:
                        raise RingDisconnected("Connection changed during clock calibration")
                    boot = codec.boot_id(value.boot_id)
                    if not self.clock.set_boot(boot):
                        continue
                    probes.append(
                        dict(
                            h0=start,
                            h1=end,
                            d2=value.t_dev_us,
                            d3=value.t_dev_tx_us,
                            boot_id=boot,
                        )
                    )
                result = self.clock.calibrate(probes)
                await self._publish("clock_sync", result)
                return result
            except Exception as exc:
                self.clock.error = str(exc)
                raise
            finally:
                self.clock.syncing = False

    async def ensure_clock(self, *, force=False, max_age_s=30):
        """Best-effort automatic calibration; recording can proceed if unavailable."""
        if (
            not getattr(self.transport, "clock_sync_supported", False)
            or not self.clock.boot_id
            or not self.is_connected
            or self.ota.lock.locked()
        ):
            return
        age = self.clock.snapshot()["age_s"]
        if force or age is None or age > max_age_s:
            try:
                await self.sync_clock()
            except Exception as exc:
                log.warning("Automatic clock calibration unavailable: %s", exc)

    async def _clock_loop(self):
        while not self._closing:
            await asyncio.sleep(30)
            await self.ensure_clock()

    async def touch_events(self, tap_ms=300, tap_move=0.08, double_ms=400, swipe_min=0.15):
        """Iterate gestures (tap, double_tap, swipe) recognized on device time."""
        down = None
        last_position = None
        last_tap = -1e12
        previous_dev = None
        # aclosing: stopping the gesture iterator releases the touch subscription at once.
        async with aclosing(self.touch()) as frames:
            async for frame in frames:
                if previous_dev is not None and frame.t_dev_us < previous_dev:
                    down, last_position, last_tap = None, None, -1e12
                previous_dev = frame.t_dev_us
                if frame.active and down is None:
                    down = frame
                if frame.active:
                    last_position = frame.position
                elif down:
                    move = (last_position or 0) - (down.position or 0)
                    duration = (frame.t_dev_us - down.t_dev_us) / 1000
                    kind = None
                    if abs(move) >= swipe_min:
                        kind = "swipe"
                    elif duration <= tap_ms and abs(move) <= tap_move:
                        kind = (
                            "double_tap" if frame.t_dev_us - last_tap <= double_ms * 1000 else "tap"
                        )
                        last_tap = frame.t_dev_us if kind == "tap" else -1e12
                    down = None
                    if kind:
                        yield TouchEvent(kind, frame.t_host, last_position, move)
