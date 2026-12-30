"""NumPy views of IMU data (needs ``pip install synosdk[numpy]``).

    data = synosdk.arrays.load_imu("session.jsonl")
    data["gyro_dps"].mean(axis=0)

NumPy is imported on first use, not when this module is imported.
"""

from .recording.reader import read_frames
from .types import ImuBatch


def _numpy():
    try:
        import numpy
    except ImportError as exc:
        raise ImportError("synosdk.arrays needs NumPy: pip install synosdk[numpy]") from exc
    return numpy


def imu_arrays(items):
    """Stack samples into arrays.

    ``items`` is an iterable of ``ImuSample`` and/or ``ImuBatch``. Returns a
    dict of arrays with one row per sample: ``t_dev_us`` (int64), ``t_host``
    (float64 seconds), ``accel_g`` and ``gyro_dps`` (N x 3), ``orientation``
    (N x 4 as w, x, y, z; NaN rows where a sample has none) and ``qvar_mv``
    (float64 millivolts; NaN where a sample has none).
    """
    np = _numpy()
    samples = []
    for item in items:
        samples.extend(item.samples if isinstance(item, ImuBatch) else (item,))
    nan = (float("nan"),) * 4
    return {
        "t_dev_us": np.array([s.t_dev_us for s in samples], dtype=np.int64),
        "t_host": np.array([s.t_host for s in samples], dtype=np.float64),
        "accel_g": np.array([s.accel_g for s in samples], dtype=np.float64).reshape(-1, 3),
        "gyro_dps": np.array([s.gyro_dps for s in samples], dtype=np.float64).reshape(-1, 3),
        "orientation": np.array(
            [nan if s.orientation is None else tuple(s.orientation) for s in samples],
            dtype=np.float64,
        ).reshape(-1, 4),
        "qvar_mv": np.array(
            [nan[0] if s.qvar_mv is None else s.qvar_mv for s in samples], dtype=np.float64
        ),
    }


def load_imu(path):
    """Read every IMU sample of a recording (JSONL or binary) into arrays."""
    return imu_arrays(
        frame[1] for frame in read_frames(path) if not isinstance(frame, dict) and frame[0] == "imu"
    )


__all__ = ["imu_arrays", "load_imu"]
