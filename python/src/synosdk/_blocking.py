"""Blocking facade: the async implementation, run on a background event loop.

Nothing here re-implements device logic. Every call is forwarded to the
``synosdk.aio`` object of the same name on one shared daemon thread
("synosdk-loop"), and the calling thread waits for the result.

Rules that follow from that design:

* callbacks (``on_touch``, ``on_sample``, ``on_batch``, OTA ``progress``) run on
  the SDK thread: keep them short, and do not call blocking SDK methods from
  them (that raises ``RingError`` instead of deadlocking);
* blocking calls take ``timeout`` in seconds and raise ``RingTimeoutError``.
"""

import asyncio
import atexit
import concurrent.futures
import inspect
import threading
import time
import weakref
from collections import deque
from contextlib import suppress
from dataclasses import replace

from .aio.ota import Ota as _AsyncOta
from .aio.power import Power as _AsyncPower
from .aio.ring import _DEFAULT_RECONNECT
from .aio.ring import ImuStream as _AsyncImuStream
from .aio.ring import Ring as _AsyncRing
from .errors import RingError, RingTimeoutError
from .hub import Hub as _AsyncHub
from .transport import BleTransport
from .transport.ble import scan as _async_scan

#: Default bound, in seconds, of a blocking command.
DEFAULT_TIMEOUT = 10.0
_POLL = 0.1  # Wait granularity; keeps Ctrl-C responsive on every platform.


class _End(Exception):
    """The source of a buffer finished normally."""


class _Portal:
    """The background event loop shared by every blocking object."""

    _instance = None
    _guard = threading.Lock()

    @classmethod
    def get(cls):
        with cls._guard:
            if cls._instance is None or not cls._instance.thread.is_alive():
                cls._instance = cls()
            return cls._instance

    def __init__(self):
        self.loop = asyncio.new_event_loop()
        self.thread = threading.Thread(target=self._main, name="synosdk-loop", daemon=True)
        self.thread.start()

    def _main(self):
        asyncio.set_event_loop(self.loop)
        self.loop.run_forever()

    @property
    def inside(self):
        return threading.current_thread() is self.thread

    def spawn(self, coro):
        """Start a coroutine on the loop without waiting for it."""
        return asyncio.run_coroutine_threadsafe(coro, self.loop)

    def run(self, coro, timeout=None):
        """Run a coroutine on the loop and wait for its result."""
        if self.inside:
            coro.close()
            raise RingError(
                "Blocking synosdk calls cannot be made from an SDK callback: callbacks run on "
                "the SDK's event-loop thread. Hand the work to your own thread instead."
            )
        future = self.spawn(coro)
        deadline = None if timeout is None else time.monotonic() + timeout
        try:
            while True:
                step = _POLL if deadline is None else min(_POLL, deadline - time.monotonic())
                try:
                    return future.result(max(0.0, step))
                except concurrent.futures.TimeoutError:
                    if future.done():
                        return future.result()  # The coroutine's own result or error.
                    if deadline is not None and time.monotonic() >= deadline:
                        raise RingTimeoutError(
                            f"Blocking call did not finish within {timeout:g} s."
                        ) from None
        except BaseException:
            future.cancel()
            raise

    def call(self, function, *args):
        """Run a plain function on the loop thread and return its result."""
        if self.inside:
            return function(*args)

        async def runner():
            return function(*args)

        return self.run(runner(), DEFAULT_TIMEOUT)


class _Buffer:
    """Bounded hand-off from the loop thread to a blocking consumer.

    ``drop_oldest`` discards the oldest item when full and counts it in
    ``dropped``; ``block`` makes the producer (and so the SDK's receive path)
    wait for the consumer.
    """

    def __init__(self, loop, maxsize, overflow):
        if maxsize < 1 or overflow not in ("drop_oldest", "block"):
            raise ValueError("maxsize must be positive; on_overflow must be drop_oldest or block")
        self._loop = loop
        self.maxsize, self.overflow = maxsize, overflow
        self.dropped = 0
        self._items = deque()
        self._cond = threading.Condition()
        self._space = asyncio.Event()
        self._closed = False
        self._error = None

    async def put(self, item):
        while True:
            with self._cond:
                if self._closed:
                    return
                full = len(self._items) >= self.maxsize
                if full and self.overflow == "drop_oldest":
                    self._items.popleft()
                    self.dropped += 1
                    full = False
                if not full:
                    self._items.append(item)
                    self._cond.notify()
                    return
                self._space.clear()
            await self._space.wait()

    def get(self, timeout=None):
        deadline = None if timeout is None else time.monotonic() + timeout
        with self._cond:
            while not self._items:
                if self._closed:
                    raise self._error or _End()
                step = _POLL if deadline is None else min(_POLL, deadline - time.monotonic())
                if step <= 0:
                    raise RingTimeoutError(f"No data within {timeout:g} s.")
                self._cond.wait(step)
            item = self._items.popleft()
        if self.overflow == "block":
            self._loop.call_soon_threadsafe(self._space.set)
        return item

    def close(self, error=None):
        with self._cond:
            if not self._closed:
                self._closed, self._error = True, error
            self._cond.notify_all()
        self._loop.call_soon_threadsafe(self._space.set)


class Feed:
    """Blocking iterator over a stream of SDK values (touch frames, events...).

    Iterate it with ``for``; :meth:`read` takes a timeout. ``overflows`` counts
    the items discarded because the consumer was too slow. Close it (or use it
    as a context manager) when you stop early.
    """

    def __init__(self, portal, make, maxsize=64, on_overflow="drop_oldest"):
        self._buffer = _Buffer(portal.loop, maxsize, on_overflow)
        self._task = portal.spawn(self._pump(make))

    async def _pump(self, make):
        error = None
        source = make()
        try:
            async for value in source:
                await self._buffer.put(value)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            error = exc
        finally:
            self._buffer.close(error)
            with suppress(Exception):
                await source.aclose()

    @property
    def overflows(self):
        return self._buffer.dropped

    def read(self, timeout=None):
        """Next value; raises ``RingTimeoutError`` after ``timeout`` seconds."""
        try:
            return self._buffer.get(timeout)
        except _End:
            raise RingError("This stream is closed.") from None

    def __iter__(self):
        return self

    def __next__(self):
        try:
            return self._buffer.get()
        except _End:
            raise StopIteration from None

    def close(self):
        """Stop receiving and release the subscription."""
        self._buffer.close()
        self._task.cancel()

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    def __del__(self):
        with suppress(Exception):
            self.close()


class CallbackHandle:
    """Returned by ``Ring.on_touch``; ``close()`` stops the callback."""

    def __init__(self, portal, handle):
        self._portal, self._handle = portal, handle

    @property
    def active(self):
        return self._handle.active

    def close(self):
        self._portal.loop.call_soon_threadsafe(self._handle.close)

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()


def _mirror(owner, name, default_timeout=DEFAULT_TIMEOUT):
    """Blocking method that forwards to the async method of the same name."""
    source = getattr(owner, name)
    signature = inspect.signature(source)

    def method(self, *args, timeout=default_timeout, **kwargs):
        return self._portal.run(getattr(self._aio, name)(*args, **kwargs), timeout)

    bound = "no bound" if default_timeout is None else f"{default_timeout:g} s"
    method.__name__ = name
    method.__qualname__ = f"{owner.__name__}.{name}"
    method.__doc__ = (
        inspect.getdoc(source) or ""
    ) + f"\n\nBlocks until done. ``timeout`` bounds the wait in seconds (default: {bound})."
    method.__signature__ = signature.replace(
        parameters=[
            *signature.parameters.values(),
            inspect.Parameter("timeout", inspect.Parameter.KEYWORD_ONLY, default=default_timeout),
        ]
    )
    return method


class ImuStream:
    """Blocking IMU stream: ``with ring.stream_imu() as imu: for sample in imu: ...``.

    Same behaviour as ``synosdk.aio.ImuStream``. Samples queue up to ``maxsize``
    batches; a slow consumer loses the oldest batches, counted in
    ``stats().queue_overflow`` (``on_overflow="block"`` applies back-pressure
    instead). :meth:`latest` always returns the newest sample without waiting.
    """

    def __init__(self, ring, profile, orientation, maxsize, on_overflow, idle_on_exit, timeout):
        self._ring, self._portal = ring, ring._portal
        self._options = dict(
            orientation=orientation,
            maxsize=maxsize,
            on_overflow=on_overflow,
            idle_on_exit=idle_on_exit,
        )
        self._profile, self._timeout = profile, timeout
        self._buffer = _Buffer(self._portal.loop, maxsize, on_overflow) if maxsize else None
        self._pending = deque()
        self._aio = None
        self._task = None

    def __enter__(self):
        async def start():
            stream = self._ring._aio.stream_imu(self._profile, **self._options)
            await stream.__aenter__()
            return stream

        self._aio = self._portal.run(start(), self._timeout)
        if self._buffer:
            self._task = self._portal.spawn(self._pump())
        return self

    async def _pump(self):
        error = None
        try:
            async for batch in self._aio.batches():
                await self._buffer.put(batch)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            error = exc
        finally:
            self._buffer.close(error)

    def __exit__(self, *args):
        if self._aio is None:
            return
        if self._buffer:
            self._buffer.close()  # Releases a producer blocked on a full queue.
        try:
            self._portal.run(self._aio.__aexit__(None, None, None), self._timeout)
        finally:
            if self._task:
                self._task.cancel()

    def _stream(self):
        if self._aio is None:
            raise RingError("Enter the stream first: with ring.stream_imu() as imu: ...")
        return self._aio

    def _queue(self):
        self._stream()
        if self._buffer is None:
            raise RingError(
                "This stream was opened with maxsize=0 (no queue): use latest() or callbacks."
            )
        return self._buffer

    def read_batch(self, timeout=None):
        """Next batch; raises ``RingTimeoutError`` after ``timeout`` seconds."""
        try:
            return self._queue().get(timeout)
        except _End:
            raise RingError("This IMU stream is closed.") from None

    def read(self, timeout=None):
        """Next sample; raises ``RingTimeoutError`` after ``timeout`` seconds."""
        while not self._pending:
            self._pending.extend(self.read_batch(timeout).samples)
        return self._pending.popleft()

    def batches(self, timeout=None):
        """Iterate batches until the stream closes. Shares the queue with samples()."""
        buffer = self._queue()
        while True:
            try:
                yield buffer.get(timeout)
            except _End:
                return

    def samples(self, timeout=None):
        """Iterate samples in physical units until the stream closes."""
        buffer = self._queue()
        while True:
            while self._pending:
                yield self._pending.popleft()
            try:
                self._pending.extend(buffer.get(timeout).samples)
            except _End:
                return

    def __iter__(self):
        return self.samples()

    def latest(self):
        """The most recent sample, or None before the first one. Never waits.

        Meant for control loops that want the current value rather than every
        sample; it is independent of the queue (``maxsize=0`` turns the queue
        off entirely).
        """
        return self._stream().latest()

    def zero(self, heading_only=False):
        return self._portal.call(self._stream().zero, heading_only)

    def clear_zero(self):
        self._portal.call(self._stream().clear_zero)

    def on_sample(self, callback):
        """Add a callback run for every sample on the SDK thread; keep it short."""
        return self._stream().on_sample(callback)

    def on_batch(self, callback):
        """Add a callback run for every batch on the SDK thread; keep it short."""
        return self._stream().on_batch(callback)

    def stats(self):
        """Snapshot of loss, queue overflow and latency."""
        stats = self._portal.call(self._stream().stats)
        dropped = self._buffer.dropped if self._buffer else 0
        return replace(stats, queue_overflow=stats.queue_overflow + dropped)

    @property
    def config(self):
        """The IMU configuration in effect."""
        return self._stream().config


ImuStream.zero.__doc__ = inspect.getdoc(_AsyncImuStream.zero)
ImuStream.clear_zero.__doc__ = inspect.getdoc(_AsyncImuStream.clear_zero)


class Recorder:
    """Blocking recorder: ``with ring.record("session.jsonl") as rec: ...``."""

    def __init__(self, ring, path, fmt, channels, timeout):
        self._ring, self._portal, self._timeout = ring, ring._portal, timeout
        self._aio = ring._aio.record(path, fmt, channels=channels)

    @property
    def path(self):
        return self._aio.path

    @property
    def sample_count(self):
        """IMU samples written so far."""
        return self._aio.sample_count

    def __enter__(self):
        self._portal.run(self._aio.__aenter__(), self._timeout)
        return self

    def __exit__(self, *args):
        self._portal.run(self._aio.__aexit__(None, None, None), self._timeout)

    def external(self, channel, data):
        """Append a custom JSON object, stamped with host time."""
        self._portal.call(self._aio.external, channel, data)


class Power:
    """Blocking ``ring.power``; see ``synosdk.aio`` for the semantics."""

    def __init__(self, ring):
        self._portal, self._aio = ring._portal, ring._aio.power

    def reboot(self, hard=False, timeout=60, *, confirm=False):
        return self._portal.run(self._aio.reboot(hard, timeout, confirm=confirm), timeout + 15)


class Ota:
    """Blocking ``ring.ota``; needs ``pip install synosdk[ota]``."""

    def __init__(self, ring):
        self._portal, self._aio = ring._portal, ring._aio.ota


_open_rings = weakref.WeakSet()


class Ring:
    """One blocking device session. Create it with :meth:`connect`.

        with synosdk.Ring.connect() as ring:
            print(ring.info.serial, ring.status().battery)

    Method names and arguments match ``synosdk.aio.Ring``; blocking calls add
    ``timeout``.
    """

    def __init__(self, portal, async_ring):
        self._portal, self._aio = portal, async_ring
        self.power = Power(self)
        self.ota = Ota(self)
        _open_rings.add(self)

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
        """Connect and return a ready :class:`Ring`; use it in a ``with`` block or close() it.

        Rings are found by their service UUID, never by name. ``address`` or
        ``serial`` selects a specific ring; with neither, the first ring found
        is used. ``transport`` replaces BLE (replay, Hub). ``timeout`` bounds
        discovery and the BLE connection attempt, in seconds; raises
        ``RingNotFound`` when no ring answers.
        """
        portal = _Portal.get()

        async def open_ring():
            ring = _AsyncRing(
                transport or BleTransport(address, serial, timeout), reconnect, serial
            )
            await ring._open()
            return ring

        # Discovery, the link setup and the handshake each stay within `timeout`.
        return cls(portal, portal.run(open_ring(), None if timeout is None else 3 * timeout + 15))

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    def __repr__(self):
        info = self._aio.info
        state = "connected" if self.is_connected else "disconnected"
        return f"<synosdk.Ring {info.serial if info else '?'} {state}>"

    def close(self, timeout=20.0):
        """Stop streaming, fail pending commands and release the connection."""
        _open_rings.discard(self)
        self._portal.run(self._aio.close(), timeout)

    @property
    def info(self):
        """Static :class:`DeviceInfo`, read when the connection was made."""
        return self._aio.info

    @property
    def is_connected(self):
        """Whether the device session is ready."""
        return self._aio.is_connected

    @property
    def rssi_dbm(self):
        """Latest RSSI observed by the host, None when unknown."""
        return self._aio.rssi_dbm

    @property
    def clock(self):
        """The device-to-host clock mapping (``clock.snapshot()`` for its state)."""
        return self._aio.clock

    @property
    def transport(self):
        return self._aio.transport

    def link_timeout(self, minimum=0.0):
        return self._aio.link_timeout(minimum)

    def stream_imu(
        self,
        profile="realtime",
        *,
        orientation=False,
        maxsize=64,
        on_overflow="drop_oldest",
        idle_on_exit=True,
        timeout=20.0,
    ):
        return ImuStream(self, profile, orientation, maxsize, on_overflow, idle_on_exit, timeout)

    def record(self, path, fmt="jsonl", *, channels=None, timeout=20.0):
        return Recorder(self, path, fmt, channels, timeout)

    def touch(self, maxsize=64, on_overflow="drop_oldest"):
        """Iterate touch frames (a :class:`Feed`). Touch needs no start command."""
        return Feed(
            self._portal, lambda: self._aio.touch(maxsize, on_overflow), maxsize, on_overflow
        )

    def touch_events(self, tap_ms=300, tap_move=0.08, double_ms=400, swipe_min=0.15):
        """Iterate gestures (tap, double_tap, swipe) recognized on device time."""
        return Feed(
            self._portal, lambda: self._aio.touch_events(tap_ms, tap_move, double_ms, swipe_min)
        )

    def on_touch(self, callback):
        """Call ``callback(frame)`` for every touch frame, on the SDK thread.

        Keep the callback short and do not call blocking SDK methods from it.
        Returns a handle; ``close()`` stops the calls.
        """
        return CallbackHandle(self._portal, self._portal.call(self._aio.on_touch, callback))

    def connection_events(self):
        """Iterate Connected, Disconnected and Reconnecting events."""
        return Feed(self._portal, self._aio.connection_events)

    def status_updates(self):
        """Iterate status notifications."""
        return Feed(self._portal, self._aio.status_updates)

    def _logs(self):
        return Feed(self._portal, self._aio._logs)


for _name in (
    "status",
    "set_imu_config",
    "set_profile",
    "start_stream",
    "stop_stream",
    "set_name",
    "ensure_clock",
):
    setattr(Ring, _name, _mirror(_AsyncRing, _name))
Ring.set_touch_config = _mirror(_AsyncRing, "set_touch_config", 20.0)
Ring.recalibrate_touch = _mirror(_AsyncRing, "recalibrate_touch", 20.0)
Ring.sync_clock = _mirror(_AsyncRing, "sync_clock", 40.0)
Ring.link_timeout.__doc__ = inspect.getdoc(_AsyncRing.link_timeout)
Ring.stream_imu.__doc__ = (inspect.getdoc(_AsyncRing.stream_imu) or "").replace(
    "async with", "with"
) + "\n\n``timeout`` bounds starting and stopping the stream, in seconds."
Ring.record.__doc__ = (
    inspect.getdoc(_AsyncRing.record) or ""
) + "\n\nUse as ``with ring.record(path) as rec``."

for _name in ("standby", "ship", "set_policy"):
    setattr(Power, _name, _mirror(_AsyncPower, _name))
Power.reboot.__doc__ = inspect.getdoc(_AsyncPower.reboot)
Ota.images = _mirror(_AsyncOta, "images", 30.0)
Ota.upgrade = _mirror(_AsyncOta, "upgrade", None)
del _name


class Hub:
    """Blocking Hub: ``with synosdk.Hub(ring) as hub: ...`` (needs the ``hub`` extra).

    Serves the connected ring to WebSocket consumers until the block exits;
    ``hub.port`` is the bound port (useful with ``port=0``).
    """

    def __init__(self, ring, host="127.0.0.1", port=8765, sinks=(), timeout=20.0):
        self._portal, self._timeout = ring._portal, timeout
        self._aio = self._portal.call(_AsyncHub, ring._aio, host, port, sinks)

    @property
    def port(self):
        return self._aio.port

    def __enter__(self):
        self._portal.run(self._aio.__aenter__(), self._timeout)
        return self

    def __exit__(self, *args):
        self._portal.run(self._aio.__aexit__(None, None, None), self._timeout)


def scan(timeout=5.0):
    """Discover advertising rings: every device advertising the SynoRing service UUID.

    Returns a list of :class:`RingAdvertisement`; the name in it is for display
    only. Blocks for ``timeout`` seconds.
    """
    return _Portal.get().run(_async_scan(timeout), timeout + 15)


@atexit.register
def _close_open_rings():
    for ring in list(_open_rings):
        with suppress(BaseException):
            ring.close(timeout=5.0)
