"""Extra Hub outputs: JSON rows over UDP or on stdout."""

import json
import socket


class UdpSink:
    """Best-effort UDP destination, one JSON object per datagram."""

    def __init__(self, host, port):
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.address = (host, port)

    def write(self, row):
        data = json.dumps(row, ensure_ascii=False).encode("utf8")
        self.socket.sendto(data, self.address)

    def close(self):
        self.socket.close()


class StdoutSink:
    """One JSON object per line on standard output."""

    def write(self, row):
        print(json.dumps(row, ensure_ascii=False), flush=True)

    def close(self):
        pass
