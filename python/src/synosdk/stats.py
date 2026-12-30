"""Stream accounting and bounded fan-out."""

import asyncio
import time
from collections import deque

from .types import Percentiles, StreamStats


class Subscription:
    """Bounded async queue for one consumer.

    ``drop_oldest`` discards the oldest item when full and counts it in
    ``dropped``; ``block`` makes the producer wait instead.
    """

    def __init__(self, maxsize=64, overflow="drop_oldest"):
        if maxsize < 1 or overflow not in ("drop_oldest", "block"):
            raise ValueError("maxsize must be positive; on_overflow must be drop_oldest or block")
        self.queue = asyncio.Queue(maxsize)
        self.overflow, self.dropped = overflow, 0
        self.closed = False
        self.closed_event = asyncio.Event()
        self.terminal = StopAsyncIteration()
        self.transform = None

    async def put(self, value):
        if self.closed:
            return
        if self.transform is not None:
            value = self.transform(value)
        if self.overflow == "drop_oldest" and self.queue.full():
            self.queue.get_nowait()
            self.dropped += 1
        if not self.queue.full():
            self.queue.put_nowait(value)
            return
        putter = asyncio.create_task(self.queue.put(value))
        closer = asyncio.create_task(self.closed_event.wait())
        try:
            await asyncio.wait((putter, closer), return_when=asyncio.FIRST_COMPLETED)
        finally:
            putter.cancel()
            closer.cancel()
            await asyncio.gather(putter, closer, return_exceptions=True)

    def close(self, error=None):
        self.closed = True
        self.closed_event.set()
        self.terminal = error or StopAsyncIteration()
        if not self.queue.full():
            self.queue.put_nowait(self.terminal)

    def __aiter__(self):
        return self

    async def __anext__(self):
        if self.closed and self.queue.empty():
            raise self.terminal
        value = await self.queue.get()
        if isinstance(value, BaseException):
            raise value
        return value


class Statistics:
    def __init__(self):
        self.seq = None
        self.drops = self.boundaries = 0
        self.times = deque(maxlen=1024)
        self.latencies = deque(maxlen=4096)

    def add(self, batch, arrival_wall):
        if batch.stream_boundary:
            self.boundaries += 1
        elif self.seq is not None:
            delta = (batch.seq - self.seq - 1) & 0xFFFFFFFF
            if delta < 0x80000000:
                self.drops += delta
        self.seq = batch.seq
        now = time.monotonic()
        self.times.append((now, len(batch.samples)))
        for s in batch.samples:
            self.latencies.append((arrival_wall - s.t_host) * 1000)

    def snapshot(self, overflow=0):
        values = sorted(self.latencies)

        def pct(p):
            return values[round((len(values) - 1) * p)] if values else 0

        span = self.times[-1][0] - self.times[0][0] if len(self.times) > 1 else 0
        rate = sum(n for _, n in list(self.times)[1:]) / span if span > 0 else 0
        return StreamStats(
            rate, self.drops, overflow, self.boundaries, Percentiles(pct(0.5), pct(0.9), pct(0.99))
        )
