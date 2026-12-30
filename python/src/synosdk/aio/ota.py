"""Three-stage MCUboot firmware updates over the existing BLE connection.

Needs ``pip install synosdk[ota]`` (smpclient); it is imported on first use.
"""

import asyncio
import functools
import hashlib
import struct
import time
from contextlib import asynccontextmanager, suppress
from pathlib import Path

from ..errors import OtaError
from ..types import ImageSlot, ReconnectPolicy

SMP_UUID = "da2e7828-fbce-4e01-ae9e-261174997c48"


@functools.cache
def _smp():
    """Import smpclient once and build the transport that shares our BLE client."""
    try:
        from smpclient import SMPClient
        from smpclient.generics import success
        from smpclient.requests.image_management import ImageStatesRead, ImageStatesWrite
        from smpclient.requests.os_management import ResetWrite
        from smpclient.transport import SMPTransport
    except ImportError as exc:
        raise OtaError(
            "setup", "firmware updates need the 'smpclient' package: pip install synosdk[ota]"
        ) from exc

    class SharedBle(SMPTransport):
        def __init__(self, client):
            self.client = client
            self.chunks = asyncio.Queue(64)
            self.buffer = bytearray()
            self._smp_server_transport_buffer_size = None

        async def connect(self, address, timeout_s):
            self.char = self.client.services.get_characteristic(SMP_UUID)
            if self.char is None:
                raise OtaError("connect", "Device does not expose the SMP service.")
            await self.client.start_notify(self.char, self._notify)

        def _notify(self, _, data):
            if self.chunks.full():
                self.chunks.get_nowait()
                self.chunks.put_nowait(OtaError("receive", "SMP receive queue overflow"))
            else:
                self.chunks.put_nowait(bytes(data))

        async def disconnect(self):
            if self.client.is_connected:
                with suppress(Exception):
                    await self.client.stop_notify(self.char)

        @property
        def mtu(self):
            return self.char.max_write_without_response_size

        async def send(self, data):
            for i in range(0, len(data), self.mtu):
                await self.client.write_gatt_char(self.char, data[i : i + self.mtu], response=False)

        async def receive(self):
            while True:
                if len(self.buffer) >= 8:
                    size = 8 + struct.unpack_from(">H", self.buffer, 2)[0]
                    if len(self.buffer) >= size:
                        data = bytes(self.buffer[:size])
                        del self.buffer[:size]
                        return data
                chunk = await self.chunks.get()
                if isinstance(chunk, Exception):
                    raise chunk
                self.buffer.extend(chunk)

        async def send_and_receive(self, data):
            await self.send(data)
            return await self.receive()

    return SharedBle, SMPClient, success, ImageStatesRead, ImageStatesWrite, ResetWrite


class Ota:
    """Image listing and confirmed upgrade (``ring.ota``)."""

    def __init__(self, ring):
        self.ring = ring
        self.lock = asyncio.Lock()

    @asynccontextmanager
    async def _client(self):
        shared_ble, smp_client = _smp()[:2]
        client = getattr(self.ring.transport, "client", None)
        if client is None:
            raise OtaError("connect", "OTA requires a direct BLE connection.")
        transport = shared_ble(client)
        smp = smp_client(transport, self.ring.transport.address, timeout_s=10)
        try:
            await smp.connect()
            yield smp
        finally:
            await transport.disconnect()

    async def images(self):
        """Read MCUboot slot metadata."""
        _, _, success, states_read, _, _ = _smp()
        async with self.lock, self._client() as client:
            response = await client.request(states_read())
            if not success(response):
                raise OtaError("images", str(response))
            return [
                ImageSlot(
                    i.slot,
                    i.version,
                    bytes(i.hash).hex(),
                    bool(i.confirmed),
                    bool(i.pending),
                    bool(i.active),
                )
                for i in response.images
            ]

    async def upgrade(self, path, progress=None, confirm_timeout_s=60):
        """Upload, mark for test, reset, then verify the active hash and confirmation.

        ``path`` is a signed MCUboot application image (``.bin``).
        ``progress(sent_bytes, total_bytes)`` is called during the upload. The
        ring reboots into the new image; this call returns the image slots once
        the new image is active and confirmed.
        """
        _, _, success, states_read, states_write, reset_write = _smp()
        image = Path(path).read_bytes()
        if len(image) < 32 or struct.unpack_from("<I", image)[0] != 0x96F3B83D:
            raise OtaError("validate", "Expected a signed MCUboot application .bin image.")
        hdr_size = struct.unpack_from("<H", image, 8)[0]
        protected_size = struct.unpack_from("<H", image, 10)[0]
        body_size = struct.unpack_from("<I", image, 12)[0]
        end = hdr_size + body_size + protected_size
        if end > len(image):
            raise OtaError("validate", "Truncated MCUboot image.")
        expected_hash = hashlib.sha256(image[:end]).digest()
        previous_policy = self.ring.reconnect
        self.ring.reconnect = previous_policy or ReconnectPolicy()
        previous_client = getattr(self.ring.transport, "client", None)
        stage = "upload"
        try:
            async with self.lock:
                async with self._client() as client:
                    async for sent in client.upload(image):
                        if progress:
                            progress(sent, len(image))
                    state = await client.request(states_read())
                    if not success(state):
                        raise OtaError(stage, str(state))
                    target = next(
                        (
                            i
                            for i in state.images
                            if not i.active and bytes(i.hash) == expected_hash
                        ),
                        None,
                    )
                    if target is None:
                        raise OtaError(stage, "Uploaded slot hash does not match the signed image.")
                    stage = "mark test"
                    marked = await client.request(states_write(hash=expected_hash, confirm=False))
                    if not success(marked):
                        raise OtaError(stage, str(marked))
                    stage = "reset"
                    try:
                        result = await client.request(reset_write())
                        if not success(result):
                            raise OtaError(stage, str(result))
                    except (TimeoutError, asyncio.TimeoutError):
                        # Some devices reboot before delivering the SMP response.
                        # Success is still decided exclusively by active hash + confirmed.
                        pass
            stage = "confirm"
            deadline = time.monotonic() + confirm_timeout_s
            # Wait for disconnect so the old ready state cannot satisfy the check.
            while (
                self.ring._ready.is_set()
                and getattr(self.ring.transport, "client", None) is previous_client
                and time.monotonic() < deadline
            ):
                await asyncio.sleep(0.1)
            while time.monotonic() < deadline:
                if self.ring._ready.is_set():
                    slots = await self.images()
                    if any(
                        s.active and s.confirmed and s.hash == expected_hash.hex() for s in slots
                    ):
                        return slots
                await asyncio.sleep(0.5)
            raise OtaError(
                stage,
                "New image was not confirmed before timeout; inspect image slots for rollback.",
            )
        except asyncio.CancelledError:
            raise
        except OtaError:
            raise
        except Exception as exc:
            raise OtaError(stage, str(exc)) from exc
        finally:
            self.ring.reconnect = previous_policy
