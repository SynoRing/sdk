"""JSONL recordings: decoded physical values, one JSON object per line."""

import json

from ..codec import json_value


class JsonlWriter:
    """Write decoded rows. Raw sensor counts are not kept in this format."""

    def __init__(self, path, header):
        self.file = open(path, "x", encoding="utf8")
        self.write({"hdr": header})

    def write(self, row):
        """Append one record."""
        self.file.write(json.dumps(json_value(row), ensure_ascii=False, allow_nan=False) + "\n")

    def close(self):
        """Flush and close the file."""
        self.file.close()


def rows(channel, value):
    """Convert a decoded value to JSON rows; an IMU batch gives one row per sample."""
    if channel == "imu":
        for index, sample in enumerate(value.samples):
            row = {"ch": "imu", **json_value(sample)}
            if index == 0:
                row.update(
                    seq=value.seq,
                    boundary=value.stream_boundary,
                    odr_hz=value.odr_hz,
                    batch_samples=len(value.samples),
                )
            yield row
    else:
        yield {"ch": channel, **json_value(value)}
