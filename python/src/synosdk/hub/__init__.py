"""Local multi-consumer Hub (needs ``pip install synosdk[hub]``).

Importing this package does not import ``websockets``; that happens when a Hub
is started.
"""

from .server import Hub
from .sinks import StdoutSink, UdpSink

__all__ = ["Hub", "StdoutSink", "UdpSink"]
