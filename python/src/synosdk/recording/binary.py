"""Binary recordings: length-prefixed protobuf records keeping the raw frames."""

import json
import struct

from .._proto import synosdk_record_pb2 as pb
from ..codec import json_value

#: Largest record a reader accepts, in bytes.
MAX_FRAME = 16 * 1024 * 1024


class BinaryWriter:
    """Write original firmware frames plus JSON side channels."""

    def __init__(self, path, header):
        self.file = open(path, "xb")
        self.external("hdr", header["t0_host"], header)

    def _write(self, record):
        data = record.SerializeToString()
        self.file.write(struct.pack("<I", len(data)) + data)

    def packet(self, channel, data, t_host, sample_t_host=(), **metadata):
        """Append one firmware frame."""
        record = pb.Record(t_host=t_host, ch=channel, sample_t_host=sample_t_host, **metadata)
        if channel not in ("imu", "touch", "status", "event"):
            raise ValueError(f"Unsupported protobuf channel: {channel}")
        getattr(record, channel).ParseFromString(data)
        self._write(record)

    def external(self, channel, t_host, data):
        """Append a JSON object on an external channel."""
        self._write(
            pb.Record(
                ch=channel,
                t_host=t_host,
                external_json=json.dumps(json_value(data), ensure_ascii=False).encode("utf8"),
            )
        )

    def close(self):
        """Flush and close the file."""
        self.file.close()


def read_binary(path):
    """Yield the records of a binary recording; reject truncated or oversized frames."""
    with open(path, "rb") as file:
        while prefix := file.read(4):
            if len(prefix) != 4:
                raise ValueError("Truncated binary recording length")
            size = struct.unpack("<I", prefix)[0]
            if size > MAX_FRAME:
                raise ValueError("Recording frame exceeds 16 MiB")
            data = file.read(size)
            if len(data) != size:
                raise ValueError("Truncated binary recording payload")
            yield pb.Record.FromString(data)
