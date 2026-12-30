"""Power commands. Each one that takes the ring off the air needs ``confirm=True``."""

import asyncio
import time
import warnings
from dataclasses import asdict

from ..errors import RingCommandError, RingTimeoutError
from ..types import ReconnectPolicy


def _require(confirm, action, consequence):
    if confirm is not True:
        raise ValueError(f"{action} requires confirm=True: {consequence}")


class Power:
    """Standby, ship mode, reboot and the automatic power policy (``ring.power``).

    Waking a ring is always a physical event; the SDK cannot do it.
    """

    def __init__(self, ring):
        self.ring = ring

    async def standby(self, *, confirm=False):
        """Enter standby (System OFF) once acknowledged; the connection ends.

        The ring wakes on touch or motion, as allowed by its power policy.
        """
        _require(confirm, "standby", "the ring disconnects and stays off until touched or moved")
        await self.ring._command("power", {"action": 0})
        self.ring._disconnect_reason = "STANDBY"

    async def ship(self, *, confirm=False):
        """Enter ship mode: the battery is cut off and only a charger wakes the ring.

        The device accepts this only while it is on the charger, unless
        ``info.capabilities.power.ship_on_battery`` is true.
        """
        _require(confirm, "ship", "only connecting a charger can wake the ring afterwards")
        await self.ring._command("power", {"action": 1})
        self.ring._disconnect_reason = "SHIP"

    async def reboot(self, hard=False, timeout=60, *, confirm=False):
        """Reboot and wait until the same ring is connected again.

        A hard reboot power-cycles through the PMIC; where that is unavailable
        the SDK falls back to a soft reboot and warns.
        """
        _require(confirm, "reboot", "the ring drops the connection while it restarts")
        previous = self.ring.reconnect
        self.ring.reconnect = previous or ReconnectPolicy()
        try:
            await self._reboot(hard, timeout)
        finally:
            self.ring.reconnect = previous

    async def _reboot(self, hard, timeout):
        generation = self.ring._generation
        if hard and not self.ring.info.capabilities.power.hard_reset_on_battery:
            status = await self.ring.status()
            if not status.battery.vin_present:
                warnings.warn("Hard reset unavailable on battery; using soft reboot.", stacklevel=2)
                hard = False
        try:
            await self.ring._command("power", {"action": 3 if hard else 2})
        except RingCommandError as exc:
            if not hard or exc.status != 2:
                raise
            warnings.warn("PMIC unavailable; using soft reboot.", stacklevel=2)
            await self.ring._command("power", {"action": 2})
        deadline = time.monotonic() + timeout
        while (
            self.ring._generation == generation or not self.ring._ready.is_set()
        ) and time.monotonic() < deadline:
            await asyncio.sleep(0.1)
        if time.monotonic() >= deadline:
            raise RingTimeoutError("Reboot did not reconnect in time; scan for the device.")

    async def set_policy(self, policy):
        """Persist the automatic standby and wake policy."""
        if not 0 <= policy.idle_timeout_s <= 604800 or not (
            policy.wake_on_touch or policy.wake_on_motion
        ):
            raise ValueError(
                "idle_timeout_s must be 0..604800 and at least one wake source is required"
            )
        await self.ring._command("set_power_policy", asdict(policy))
