"""The ``synosdk`` command: scan, inspect, stream, record, replay, update, hub, dump."""

import argparse
import asyncio
import json
import sys
from contextlib import AsyncExitStack

from ._version import __version__
from .aio import Ring, scan
from .codec import json_value
from .errors import RingError
from .protocol import PROTOCOL_VERSION
from .recording.jsonl import rows
from .recording.reader import read_frames
from .tools import dump
from .types import StreamProfile


def emit(value):
    print(json.dumps(json_value(value), ensure_ascii=False), flush=True)


async def _run(args):
    if args.command == "scan":
        for adv in await scan(args.timeout):
            emit(adv)
        return
    if args.command == "replay":
        previous = None
        for frame in read_frames(args.path):
            if isinstance(frame, dict):
                emit(frame)
                continue
            channel, value, stamp = frame
            if args.speed and stamp and previous is not None:
                await asyncio.sleep(max(0, (stamp - previous) / args.speed))
            if channel in ("imu", "touch", "status", "log"):
                for row in rows(channel, value):
                    row.setdefault("t_host", stamp)
                    emit(row)
            elif isinstance(value, dict):
                emit(value)
            previous = stamp or previous
        return
    transport = None
    if args.hub_url:
        from .transport.hub import HubTransport

        transport = HubTransport(args.hub_url)
    async with Ring.connect(
        address=args.address, serial=args.serial, transport=transport, timeout=args.timeout
    ) as ring:
        if args.command == "info":
            info = json_value(ring.info)
            info["protocol"] = ring.info.protocol
            emit({"info": info, "status": await ring.status()})
        elif args.command == "battery":

            async def watch_battery():
                previous = object()

                def show(status):
                    nonlocal previous
                    if status.battery != previous:
                        emit({"battery": status.battery})
                        previous = status.battery

                show(await ring.status())
                async for status in ring.status_updates():
                    show(status)

            try:
                if args.duration:
                    await asyncio.wait_for(watch_battery(), args.duration)
                else:
                    await watch_battery()
            except asyncio.TimeoutError:
                pass
        elif args.command == "ota":
            emit(await ring.ota.upgrade(args.path))
        elif args.command == "hub":
            from .hub import Hub, StdoutSink, UdpSink

            host, _, port = args.ws.rpartition(":")
            sinks = [StdoutSink()] if args.stdout else []
            if args.udp:
                udp_host, _, udp_port = args.udp.rpartition(":")
                sinks.append(UdpSink(udp_host or "127.0.0.1", int(udp_port)))
            async with AsyncExitStack() as stack:
                if args.record:
                    await stack.enter_async_context(
                        ring.record(args.record, "bin" if args.record.endswith(".bin") else "jsonl")
                    )
                hub = await stack.enter_async_context(
                    Hub(ring, host or "127.0.0.1", int(port), sinks)
                )
                if args.record or sinks:
                    hub.arbiter.profile("sinks", StreamProfile.RECORD)
                    await hub._apply()
                await asyncio.Event().wait()
        else:
            async with AsyncExitStack() as stack:
                tasks = []
                if args.command == "record":
                    await stack.enter_async_context(
                        ring.record(args.path, "bin" if args.path.endswith(".bin") else "jsonl")
                    )

                async def consume(source, channel):
                    async for value in source:
                        if args.command == "listen":
                            for row in rows(channel, value):
                                emit(row)

                if args.command == "record" or args.imu or not args.touch:
                    stream = await stack.enter_async_context(
                        ring.stream_imu(args.profile, orientation=args.orientation)
                    )
                    tasks.append(asyncio.create_task(consume(stream.batches(), "imu")))
                if args.command == "record" or args.touch:
                    tasks.append(asyncio.create_task(consume(ring.touch(), "touch")))
                try:
                    if args.duration:
                        await asyncio.wait_for(asyncio.gather(*tasks), args.duration)
                    else:
                        await asyncio.gather(*tasks)
                except asyncio.TimeoutError:
                    pass
                finally:
                    for task in tasks:
                        task.cancel()
                    await asyncio.gather(*tasks, return_exceptions=True)


_HELP = {
    "scan": "list rings in range (matched by service UUID)",
    "info": "print device info and status",
    "listen": "print live IMU and/or touch data as JSON lines",
    "record": "record a session to a .jsonl or .bin file",
    "replay": "print a recording as JSON lines",
    "ota": "upload a signed firmware image (needs synosdk[ota])",
    "hub": "share one ring with several programs over WebSocket (needs synosdk[hub])",
    "battery": "print battery and charger state when it changes",
    "dump": "decode '<channel> <hex>' lines from stdin to JSON lines (no ring needed)",
}


def build_parser():
    parser = argparse.ArgumentParser(prog="synosdk", description="SynoRing command-line tool.")
    parser.add_argument(
        "--version",
        action="version",
        version=f"synosdk {__version__} (protocol {PROTOCOL_VERSION})",
    )
    sub = parser.add_subparsers(dest="command", required=True)
    for command, text in _HELP.items():
        p = sub.add_parser(command, help=text, description=text)
        if command == "scan":
            p.add_argument("--timeout", type=float, default=5, help="scan seconds")
            continue
        if command == "dump":
            dump.add_arguments(p)
            continue
        if command != "replay":
            p.add_argument("--address", help="connect to this BLE address")
            p.add_argument("--serial", help="connect to the ring with this serial number")
            p.add_argument("--timeout", type=float, default=15, help="discovery timeout, seconds")
            p.add_argument(
                "--hub-url", help="use a running Hub instead of BLE, e.g. ws://127.0.0.1:8765"
            )
        if command == "battery":
            p.add_argument("--duration", type=float, help="watch seconds; omit to keep watching")
        if command in ("record", "replay", "ota"):
            p.add_argument("path")
        if command in ("listen", "record"):
            p.add_argument("--imu", action="store_true")
            p.add_argument("--touch", action="store_true")
            p.add_argument(
                "--profile",
                choices=("realtime", "record"),
                default="record" if command == "record" else "realtime",
            )
            p.add_argument("--orientation", action="store_true", help="include orientation")
            p.add_argument("--duration", type=float, help="stop after this many seconds")
        if command == "replay":
            p.add_argument("--speed", type=float, help="time scale; omit for full speed")
        if command == "hub":
            p.add_argument("--ws", default="127.0.0.1:8765", help="host:port to listen on")
            p.add_argument("--udp", help="also send JSON rows to host:port over UDP")
            p.add_argument("--record", help="also record to this file")
            p.add_argument("--stdout", action="store_true", help="also print JSON rows")
    return parser


def main(argv=None):
    """Entry point of the ``synosdk`` console script; returns the exit status."""
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.command == "dump":
        return dump.run(args)
    if getattr(args, "speed", None) is not None and args.speed <= 0:
        parser.error("--speed must be positive")
    try:
        asyncio.run(_run(args))
    except KeyboardInterrupt:
        pass
    except RingError as exc:
        parser.exit(2, f"synosdk: {exc}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
