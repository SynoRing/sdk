"""Replaceable packet transport."""

from abc import ABC, abstractmethod
from dataclasses import dataclass

from ..protocol import UUIDS

__all__ = ["UUIDS", "Packet", "Transport"]


@dataclass(frozen=True)
class Packet:
    """Raw bytes (or decoded replay/Hub data) with its monotonic arrival time."""

    channel: str
    data: object
    arrival: float


class Transport(ABC):
    """Transport interface, implemented for BLE, recordings and the Hub."""

    address = ""
    rssi_dbm = None
    writable = True
    ingress_overflow = 0

    @abstractmethod
    async def connect(self):
        """Open the connection."""

    @abstractmethod
    async def disconnect(self):
        """Close the connection and release resources."""

    @abstractmethod
    async def read(self, channel):
        """Read the ``info`` or ``status`` attribute."""

    @abstractmethod
    async def write(self, data):
        """Send command bytes."""

    @abstractmethod
    async def subscribe(self, channel):
        """Enable notifications on a channel."""

    @abstractmethod
    async def unsubscribe(self, channel):
        """Disable notifications on a channel."""

    @abstractmethod
    def packets(self):
        """Iterate packets until the connection ends."""
