"""Discovery matches on the service UUID only; the advertised name never matters."""

import asyncio
import time
from types import SimpleNamespace

import pytest

from synosdk import SERVICE_UUID, RingError, RingIdentityChanged, RingNotFound
from synosdk._proto import synoring_pb2 as pb
from synosdk.aio import Ring
from synosdk.aio import scan as async_scan
from synosdk.protocol import PROTO_VERSION, UUIDS
from synosdk.transport import ble
from synosdk.transport.ble import BleTransport, is_ring

OTHER_UUID = "0000180f-0000-1000-8000-00805f9b34fb"
BOOT = 7


class Air:
    """A fake radio environment: advertising devices and their GATT contents."""

    def __init__(self):
        self.devices = []
        self.connected = []
        self.attempts = []

    def add(self, address, name, uuids, serial=None, info=True, rssi=-50):
        device = SimpleNamespace(address=address, name=name)
        adv = SimpleNamespace(local_name=name, service_uuids=list(uuids), rssi=rssi)
        self.devices.append((device, adv, serial, info))
        return device

    def install(self, monkeypatch):
        air = self

        class Scanner:
            @staticmethod
            async def discover(timeout=5.0, return_adv=False, **kwargs):
                assert return_adv and not kwargs
                return {d.address: (d, a) for d, a, _, _ in air.devices}

            @staticmethod
            async def find_device_by_filter(match, timeout=10.0, **kwargs):
                assert timeout > 0 and not kwargs
                for device, adv, _, _ in air.devices:
                    if match(device, adv):
                        return device
                await asyncio.sleep(min(timeout, 0.01))
                return None

        class Client:
            def __init__(self, device, disconnected_callback=None, timeout=None, **kwargs):
                self.device, self.lost = device, disconnected_callback
                self.is_connected = False
                _, _, self.serial, self.has_info = next(
                    entry for entry in air.devices if entry[0] is device
                )
                self.notifying = {}
                self.services = SimpleNamespace(get_characteristic=self.characteristic)

            def characteristic(self, uuid):
                return uuid if self.has_info and uuid in UUIDS.values() else None

            async def connect(self):
                air.attempts.append(self.device.address)
                self.is_connected = True
                air.connected.append(self.device.address)

            async def disconnect(self):
                if self.is_connected:
                    self.is_connected = False
                    air.connected.remove(self.device.address)
                    self.lost(self)

            async def read_gatt_char(self, uuid):
                if uuid == UUIDS["info"]:
                    return pb.DeviceInfo(
                        proto_version=PROTO_VERSION,
                        boot_id=BOOT,
                        serial=self.serial,
                        name=self.device.name,
                        caps=pb.Capabilities(
                            odr_hz=[240],
                            accel_fs_g=[4],
                            gyro_fs_dps=[2000],
                            batch_min=1,
                            batch_max=12,
                            profiles=[0, 1, 2],
                        ),
                    ).SerializeToString()
                return pb.DeviceStatus(
                    odr_hz=240, accel_fs_g=4, gyro_fs_dps=2000, batch_size=2, boot_id=BOOT
                ).SerializeToString()

            async def start_notify(self, uuid, callback):
                self.notifying[uuid] = callback

            async def stop_notify(self, uuid):
                self.notifying.pop(uuid, None)

            async def write_gatt_char(self, uuid, data, response=False):
                assert uuid == UUIDS["command"] and response
                cmd = pb.Command.FromString(bytes(data))
                notify = self.notifying[UUIDS["event"]]
                if cmd.WhichOneof("cmd") == "get_device_time":
                    now = round(time.monotonic() * 1e6)
                    reply = pb.TimeReply(
                        req_id=cmd.req_id, t_dev_us=now, t_dev_tx_us=now, boot_id=BOOT
                    )
                    notify(None, bytearray(pb.Event(time_reply=reply).SerializeToString()))
                notify(None, bytearray(pb.Event(ack=pb.Ack(req_id=cmd.req_id)).SerializeToString()))

        monkeypatch.setattr(ble, "_bleak", lambda: (Client, Scanner))
        return self


@pytest.fixture
def air(monkeypatch):
    return Air().install(monkeypatch)


def test_is_ring_checks_only_the_service_uuid():
    assert SERVICE_UUID == "f3a10000-5b2e-4c7d-9a6f-1e8c2d4b7a90"
    assert is_ring([SERVICE_UUID])
    assert is_ring([OTHER_UUID, SERVICE_UUID.upper()])
    assert not is_ring([OTHER_UUID])
    assert not is_ring([])
    assert not is_ring(None)


async def test_scan_lists_devices_by_uuid_whatever_their_name(air):
    air.add("AA:01", "SynoRing_0001", [SERVICE_UUID], rssi=-40)
    air.add("AA:02", "Kitchen scale", [SERVICE_UUID])  # renamed ring: still a ring
    air.add("AA:03", "", [SERVICE_UUID])  # name not received yet
    air.add("AA:04", "SynoRing_FAKE", [OTHER_UUID])  # right name, wrong service
    air.add("AA:05", "RingV1-1234", [])
    found = await async_scan(timeout=0.1)
    assert [(a.address, a.name, a.rssi_dbm) for a in found] == [
        ("AA:01", "SynoRing_0001", -40),
        ("AA:02", "Kitchen scale", -50),
        ("AA:03", "", -50),
    ]


async def test_connect_ignores_names_and_takes_the_first_ring(air):
    air.add("AA:04", "SynoRing_FAKE", [OTHER_UUID], serial="IMPOSTOR")
    air.add("AA:02", "Kitchen scale", [SERVICE_UUID], serial="S2")
    async with Ring.connect(reconnect=None, timeout=1) as ring:
        assert ring.info.serial == "S2"
        assert ring.info.ble_address == "AA:02"
        assert ring.info.name == "Kitchen scale"
        assert ring.rssi_dbm == -50
        assert air.attempts == ["AA:02"]
        # The handshake ran over the fake GATT link, including clock calibration.
        assert ring.clock.snapshot()["state"] == "synced"
        assert ring.clock.boot_id == "0000000000000007"
    assert not air.connected


async def test_connect_by_serial_confirms_it_from_info(air):
    air.add("AA:01", "SynoRing_0001", [SERVICE_UUID], serial="S1")
    air.add("AA:02", "SynoRing_0002", [SERVICE_UUID], serial="S2")
    air.add("AA:03", "SynoRing_0003", [SERVICE_UUID], serial="S3")
    async with Ring.connect(serial="S3", reconnect=None, timeout=1) as ring:
        assert ring.info.serial == "S3"
        assert ring.transport.address == "AA:03"
        # The two other rings were tried, rejected on their serial and released.
        assert air.attempts == ["AA:01", "AA:02", "AA:03"]
        assert air.connected == ["AA:03"]
        # A rejected candidate's disconnect must not end the chosen session.
        await asyncio.sleep(0.02)
        assert ring.is_connected
    assert not air.connected


async def test_connect_by_serial_not_in_range_reports_what_was_seen(air):
    air.add("AA:01", "SynoRing_0001", [SERVICE_UUID], serial="S1")
    air.add("AA:04", "S9", [OTHER_UUID], serial="S9")  # the "name" is never a selector
    with pytest.raises(RingNotFound, match=r"serial S9 .*seen: S1"):
        async with Ring.connect(serial="S9", reconnect=None, timeout=0.2):
            pass
    assert air.attempts == ["AA:01"] and not air.connected


async def test_connect_by_address_is_case_insensitive_and_verifies_serial(air):
    air.add("AA:BB:01", "SynoRing_0001", [SERVICE_UUID], serial="S1")
    air.add("AA:BB:02", "SynoRing_0002", [SERVICE_UUID], serial="S2")
    async with Ring.connect(address="aa:bb:02", reconnect=None, timeout=1) as ring:
        assert ring.info.serial == "S2"
        assert air.attempts == ["AA:BB:02"]
    with pytest.raises(RingIdentityChanged, match="Expected serial S1, got S2"):
        async with Ring.connect(address="AA:BB:02", serial="S1", reconnect=None, timeout=1):
            pass
    assert not air.connected


async def test_nothing_advertising_the_service_is_not_found(air):
    air.add("AA:04", "SynoRing_FAKE", [OTHER_UUID], serial="X")
    with pytest.raises(RingNotFound, match="No ring found"):
        async with Ring.connect(reconnect=None, timeout=0.05):
            pass
    with pytest.raises(RingNotFound, match="address AA:99"):
        async with Ring.connect(address="AA:99", reconnect=None, timeout=0.05):
            pass
    assert not air.attempts


async def test_device_with_the_service_but_no_info_characteristic_is_refused(air):
    air.add("AA:01", "SynoRing_0001", [SERVICE_UUID], serial="S1", info=False)
    with pytest.raises(RingError, match="INFO"):
        async with Ring.connect(reconnect=None, timeout=0.2):
            pass
    assert not air.connected


def test_transport_has_no_name_parameter():
    import inspect

    assert list(inspect.signature(BleTransport).parameters) == ["address", "serial", "timeout"]
    assert "name" not in inspect.signature(Ring.connect).parameters
