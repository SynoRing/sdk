"""Direct BLE transport (bleak), running on the caller's event loop.

Discovery matches on the advertised SynoRing service UUID and nothing else.
The advertised name is reported for display but never used to find or select
a ring: pick a specific ring by address, or by serial number, which is
confirmed from the INFO characteristic after connecting.
"""

import asyncio
import time

from .._proto import synoring_pb2 as pb
from ..errors import RingDisconnected, RingError, RingNotFound
from ..protocol import SERVICE_UUID
from ..types import RingAdvertisement
from .base import UUIDS, Packet, Transport

_DIS = (
    ("manufacturer", "2a29"),
    ("serial", "2a25"),
    ("model", "2a24"),
    ("fw_version", "2a26"),
    ("hw_revision", "2a27"),
)


def _bleak():
    """Import bleak on first use, so the rest of the SDK works without it."""
    try:
        from bleak import BleakClient, BleakScanner
    except ImportError as exc:
        raise RingError("BLE needs the 'bleak' package: pip install synosdk") from exc
    return BleakClient, BleakScanner


def is_ring(service_uuids):
    """True when an advertisement carries the SynoRing service UUID."""
    return any(str(uuid).lower() == SERVICE_UUID for uuid in service_uuids or ())


async def scan(timeout=5.0):
    """Discover advertising rings: every device advertising the service UUID."""
    _, scanner = _bleak()
    found = await scanner.discover(timeout=timeout, return_adv=True)
    return [
        RingAdvertisement(adv.local_name or device.name or "", device.address, adv.rssi)
        for device, adv in found.values()
        if is_ring(adv.service_uuids)
    ]


class BleTransport(Transport):
    """Direct connection to one ring.

    ``address`` selects a ring by BLE address (on macOS: the CoreBluetooth
    UUID). ``serial`` selects by serial number: candidates advertising the
    service UUID are connected in turn until INFO reports that serial. With
    neither, the first ring found is used.
    """

    clock_sync_supported = True

    def __init__(self, address=None, serial=None, timeout=15):
        self.address, self.serial, self.timeout = address, serial, timeout
        self.client = None
        self.queue = asyncio.Queue(512)
        self.subscribed = set()
        self.ingress_overflow = 0
        self.dis = {}

    def _lost(self, client):
        if client is not self.client:
            return  # A candidate that was rejected or replaced; not this session's link.
        if self.queue.full():
            self.queue.get_nowait()
        self.queue.put_nowait(None)

    async def connect(self):
        self.subscribed.clear()
        client_type, scanner = _bleak()
        # Once a ring has been chosen its address is kept, so reconnects return
        # to the same device; the session then verifies the serial again.
        by_serial = self.serial is not None and not self.address
        deadline = time.monotonic() + self.timeout
        rejected = {}

        def match(device, adv):
            if self.address:
                matched = device.address.casefold() == self.address.casefold()
            else:
                matched = is_ring(adv.service_uuids) and device.address not in rejected
            if matched:
                self.rssi_dbm = adv.rssi
            return matched

        while True:
            remaining = deadline - time.monotonic()
            device = (
                await scanner.find_device_by_filter(match, timeout=remaining)
                if remaining > 0
                else None
            )
            if device is None:
                raise RingNotFound(self._not_found(rejected))
            await self._attach(client_type, device)
            if not by_serial:
                break
            serial = pb.DeviceInfo.FromString(await self.read("info")).serial
            if serial == self.serial:
                break
            rejected[device.address] = serial
            await self.disconnect()
        self.address = device.address

    def _not_found(self, rejected):
        if self.address:
            return f"Ring not found at address {self.address}; move it closer or wake it."
        if self.serial is not None:
            seen = ", ".join(sorted(rejected.values())) or "none"
            return (
                f"No ring with serial {self.serial} found (other rings seen: {seen}); "
                "move it closer or wake it."
            )
        return "No ring found; move it closer or wake it."

    async def _attach(self, client_type, device):
        self.queue = asyncio.Queue(512)
        self.client = client_type(
            device,
            disconnected_callback=self._lost,
            timeout=self.timeout,
            winrt={"use_cached_services": False},
        )
        await self.client.connect()
        if not self.client.services.get_characteristic(UUIDS["info"]):
            await self.disconnect()
            raise RingError(
                f"Device {device.address} advertises the SynoRing service but has no INFO "
                "characteristic; it is not a supported ring."
            )
        self.dis = {}
        for name, short in _DIS:
            char = f"0000{short}-0000-1000-8000-00805f9b34fb"
            if self.client.services.get_characteristic(char):
                self.dis[name] = bytes(await self.client.read_gatt_char(char)).decode("utf8")

    async def disconnect(self):
        if self.client:
            await self.client.disconnect()
        self.subscribed.clear()

    async def read(self, channel):
        if not self.client or not self.client.is_connected:
            raise RingDisconnected("Ring is disconnected; wait for reconnection.")
        return bytes(await self.client.read_gatt_char(UUIDS[channel]))

    async def write(self, data):
        if not self.client or not self.client.is_connected:
            raise RingDisconnected("Ring is disconnected; command was not sent.")
        await self.client.write_gatt_char(UUIDS["command"], data, response=True)

    async def subscribe(self, channel):
        if channel in self.subscribed:
            return

        def notify(_, data):
            packet = Packet(channel, bytes(data), time.monotonic())
            if self.queue.full():
                self.queue.get_nowait()
                self.ingress_overflow += 1
            self.queue.put_nowait(packet)

        await self.client.start_notify(UUIDS[channel], notify)
        self.subscribed.add(channel)

    async def unsubscribe(self, channel):
        if channel in self.subscribed:
            if self.client and self.client.is_connected:
                await self.client.stop_notify(UUIDS[channel])
            self.subscribed.discard(channel)

    async def packets(self):
        while True:
            item = await self.queue.get()
            if item is None:
                return
            yield item
