"""Async API: the implementation everything else in ``synosdk`` is built on.

    import asyncio
    from synosdk import aio

    async def main():
        async with aio.Ring.connect() as ring:
            async with ring.stream_imu(orientation=True) as imu:
                async for sample in imu:
                    print(sample.accel_g, sample.orientation)

    asyncio.run(main())

The blocking API at the top level (``synosdk.Ring``) runs exactly this code on
a background event loop; method names and arguments are the same.
"""

from ..hub import Hub
from ..transport import BleTransport, ReplayTransport, Transport
from ..transport.ble import scan
from ..transport.hub import HubTransport
from .ring import CallbackHandle, ImuStream, Ring

__all__ = [
    "BleTransport",
    "CallbackHandle",
    "Hub",
    "HubTransport",
    "ImuStream",
    "ReplayTransport",
    "Ring",
    "Transport",
    "scan",
]
