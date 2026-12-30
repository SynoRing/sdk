// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cmath>

namespace synosdk {

/// Three components in sensor axis order.
struct Vec3 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

/// Roll, pitch and yaw in degrees (aerospace Z-Y-X sequence).
struct EulerAngles {
    double roll_deg = 0.0;
    double pitch_deg = 0.0;
    double yaw_deg = 0.0;
};

/// Unit quaternion, Hamilton convention, scalar first.
///
/// Orientation samples rotate a vector from the sensor frame into a
/// gravity-aligned reference frame (Z up): `v_ref = q.rotate(v_sensor)`.
/// The ring has no magnetometer, so the heading of that reference frame is
/// arbitrary and drifts slowly.
struct Quaternion {
    double w = 1.0;
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;

    constexpr Quaternion conjugate() const noexcept { return {w, -x, -y, -z}; }

    double norm() const noexcept { return std::sqrt(w * w + x * x + y * y + z * z); }

    /// Unit-length copy; the identity when the norm is zero or not finite.
    Quaternion normalized() const noexcept {
        const double n = norm();
        if (!(n > 0.0) || !std::isfinite(n)) {
            return {};
        }
        return {w / n, x / n, y / n, z / n};
    }

    /// The same rotation with `w >= 0` (q and -q describe one rotation).
    constexpr Quaternion canonical() const noexcept {
        return w < 0.0 ? Quaternion{-w, -x, -y, -z} : *this;
    }

    /// Rotate a vector: `q * v * conjugate(q)`.
    Vec3 rotate(const Vec3& v) const noexcept {
        // v + 2w(u x v) + 2 u x (u x v), with u = (x, y, z).
        const double cx = y * v.z - z * v.y;
        const double cy = z * v.x - x * v.z;
        const double cz = x * v.y - y * v.x;
        return {
            v.x + 2.0 * (w * cx + y * cz - z * cy),
            v.y + 2.0 * (w * cy + z * cx - x * cz),
            v.z + 2.0 * (w * cz + x * cy - y * cx),
        };
    }

    /// Roll (about X), pitch (about Y) and yaw (about Z) in degrees.
    EulerAngles euler() const noexcept {
        constexpr double deg = 57.29577951308232;
        const double sinp = 2.0 * (w * y - z * x);
        EulerAngles e;
        e.roll_deg = std::atan2(2.0 * (w * x + y * z), 1.0 - 2.0 * (x * x + y * y)) * deg;
        e.pitch_deg = (sinp >= 1.0 ? 90.0 : sinp <= -1.0 ? -90.0 : std::asin(sinp) * deg);
        e.yaw_deg = std::atan2(2.0 * (w * z + x * y), 1.0 - 2.0 * (y * y + z * z)) * deg;
        return e;
    }

    /// The heading part of this orientation: a rotation about the reference Z
    /// axis by the yaw angle of `euler()`. `heading().conjugate() * q` keeps
    /// roll and pitch and has zero yaw. Yaw is ill-defined at +-90 deg pitch.
    Quaternion heading() const noexcept {
        const double half_yaw =
            0.5 * std::atan2(2.0 * (w * z + x * y), 1.0 - 2.0 * (y * y + z * z));
        return {std::cos(half_yaw), 0.0, 0.0, std::sin(half_yaw)};
    }
};

/// Hamilton product: `(a * b).rotate(v) == a.rotate(b.rotate(v))`.
constexpr Quaternion operator*(const Quaternion& a, const Quaternion& b) noexcept {
    return {
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
    };
}

/// How `Tare` (and `ImuStream::zero`) picks the new reference.
enum class ZeroMode {
    /// The current pose becomes the identity. The reference frame is then the
    /// sensor frame at the moment of the call and is no longer gravity-aligned.
    Full,
    /// Only the heading is reset: yaw reads zero, the reference stays Z-up.
    Heading,
};

/// SDK-side zeroing of orientation. Nothing is sent to the ring.
///
/// `apply(q)` returns `conjugate(reference) * q`, so the pose captured by
/// `zero()` maps to the identity (Full) or to zero yaw (Heading).
class Tare {
public:
    /// Capture `current` as the new reference.
    void zero(const Quaternion& current, ZeroMode mode = ZeroMode::Full) noexcept {
        const Quaternion ref =
            mode == ZeroMode::Heading ? current.heading() : current.normalized();
        inverse_ = ref.conjugate();
        active_ = true;
    }

    /// Forget the reference; `apply` becomes a pass-through.
    void clear() noexcept {
        inverse_ = {};
        active_ = false;
    }

    bool active() const noexcept { return active_; }

    /// Orientation relative to the captured reference, with `w >= 0`.
    Quaternion apply(const Quaternion& q) const noexcept {
        return active_ ? (inverse_ * q).normalized().canonical() : q;
    }

private:
    Quaternion inverse_{};
    bool active_ = false;
};

}  // namespace synosdk
