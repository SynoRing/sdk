"""Orientation helpers: quaternion math, wire decoding and SDK-side zeroing.

The ring reports orientation as a unit quaternion that rotates the sensor frame
into a gravity-aligned reference frame (Z up). There is no magnetometer, so the
heading (yaw) is relative to an arbitrary start direction and drifts slowly.
"""

import math
import struct
from typing import NamedTuple


class Quaternion(NamedTuple):
    """Unit quaternion ``(w, x, y, z)``; a plain tuple with a few helpers."""

    w: float = 1.0
    x: float = 0.0
    y: float = 0.0
    z: float = 0.0

    def conjugate(self):
        """The inverse rotation (for a unit quaternion)."""
        return Quaternion(self.w, -self.x, -self.y, -self.z)

    def multiply(self, other):
        """Hamilton product ``self * other``: apply ``other`` first, then ``self``."""
        aw, ax, ay, az = self
        bw, bx, by, bz = other
        return Quaternion(
            aw * bw - ax * bx - ay * by - az * bz,
            aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw,
        )

    def __mul__(self, other):
        if isinstance(other, Quaternion):
            return self.multiply(other)
        return NotImplemented

    def __rmul__(self, other):
        return NotImplemented

    def normalized(self):
        """Unit length with ``w >= 0`` (``q`` and ``-q`` are the same rotation)."""
        norm = math.sqrt(sum(v * v for v in self))
        if norm == 0:
            return Quaternion()
        if self.w < 0:
            norm = -norm
        return Quaternion(*(v / norm for v in self))

    def rotate(self, vector):
        """Rotate a 3-vector from the sensor frame into the reference frame."""
        w, x, y, z = self
        vx, vy, vz = vector
        # v + 2 * q_vec x (q_vec x v + w * v)
        cx = y * vz - z * vy + w * vx
        cy = z * vx - x * vz + w * vy
        cz = x * vy - y * vx + w * vz
        return (
            vx + 2 * (y * cz - z * cy),
            vy + 2 * (z * cx - x * cz),
            vz + 2 * (x * cy - y * cx),
        )

    def to_euler(self, degrees=True):
        """``(roll, pitch, yaw)`` about X, Y, Z, applied in Z-Y-X order.

        Pitch is limited to +/-90 degrees; roll and yaw are ill-defined there.
        """
        w, x, y, z = self
        roll = math.atan2(2 * (w * x + y * z), 1 - 2 * (x * x + y * y))
        pitch = math.asin(max(-1.0, min(1.0, 2 * (w * y - z * x))))
        yaw = math.atan2(2 * (w * z + x * y), 1 - 2 * (y * y + z * z))
        if degrees:
            return (math.degrees(roll), math.degrees(pitch), math.degrees(yaw))
        return (roll, pitch, yaw)


def decode_orientation(data, count):
    """Decode ``ImuBatch.orientation`` into one quaternion (or None) per sample.

    The field holds exactly 6 bytes per sample: x, y, z as little-endian int16
    scaled by 1/32767, with ``w = sqrt(max(0, 1 - x*x - y*y - z*z))``. Any other
    length (including empty, i.e. orientation disabled) yields None for every
    sample.
    """
    if count == 0 or len(data) != 6 * count:
        return (None,) * count
    result = []
    for xi, yi, zi in struct.iter_unpack("<hhh", data):
        x, y, z = xi / 32767, yi / 32767, zi / 32767
        result.append(Quaternion(math.sqrt(max(0.0, 1 - x * x - y * y - z * z)), x, y, z))
    return tuple(result)


class Tare:
    """SDK-side zero reference; nothing is sent to the ring.

    After :meth:`zero`, :meth:`apply` reports orientations relative to the
    stored reference: the reference pose itself maps to the identity. With
    ``heading_only=True`` only the yaw is zeroed, so the result stays
    gravity-aligned (roll and pitch keep their meaning).
    """

    def __init__(self):
        self.reference = None
        self._inverse = None

    def zero(self, orientation, heading_only=False):
        """Store ``orientation`` as the new reference and return it."""
        if orientation is None:
            raise ValueError("No orientation to use as the zero reference")
        reference = Quaternion(*orientation)
        if heading_only:
            half = reference.to_euler(degrees=False)[2] / 2
            reference = Quaternion(math.cos(half), 0.0, 0.0, math.sin(half))
        self.reference = reference
        self._inverse = reference.conjugate()
        return reference

    def clear(self):
        """Forget the reference; orientations pass through unchanged again."""
        self.reference = self._inverse = None

    def apply(self, orientation):
        """Orientation relative to the reference (None stays None)."""
        if orientation is None or self._inverse is None:
            return orientation
        return self._inverse.multiply(orientation).normalized()


__all__ = ["Quaternion", "Tare", "decode_orientation"]
