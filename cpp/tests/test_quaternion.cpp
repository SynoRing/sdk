// SPDX-License-Identifier: Apache-2.0
#include <cmath>

#include "harness.hpp"
#include "synosdk/quaternion.hpp"

using namespace synosdk;

namespace {

const double pi = 3.14159265358979323846;

Quaternion axis_angle(double ax, double ay, double az, double degrees) {
    const double half = degrees * pi / 360.0;
    const double s = std::sin(half);
    return {std::cos(half), ax * s, ay * s, az * s};
}

void check_vec(const Vec3& v, double x, double y, double z) {
    CHECK_NEAR(v.x, x, 1e-12);
    CHECK_NEAR(v.y, y, 1e-12);
    CHECK_NEAR(v.z, z, 1e-12);
}

void check_quat(const Quaternion& a, const Quaternion& b) {
    CHECK_NEAR(a.w, b.w, 1e-12);
    CHECK_NEAR(a.x, b.x, 1e-12);
    CHECK_NEAR(a.y, b.y, 1e-12);
    CHECK_NEAR(a.z, b.z, 1e-12);
}

}  // namespace

TEST(quaternion, rotation_and_product) {
    const Quaternion identity;
    check_vec(identity.rotate({1, 2, 3}), 1, 2, 3);
    // A quarter turn about Z takes X to Y.
    const Quaternion yaw90 = axis_angle(0, 0, 1, 90);
    check_vec(yaw90.rotate({1, 0, 0}), 0, 1, 0);
    check_vec(yaw90.rotate({0, 1, 0}), -1, 0, 0);
    check_vec(yaw90.rotate({0, 0, 1}), 0, 0, 1);
    // (a * b) applies b first.
    const Quaternion pitch90 = axis_angle(0, 1, 0, 90);
    const Vec3 composed = (yaw90 * pitch90).rotate({1, 0, 0});
    const Vec3 stepwise = yaw90.rotate(pitch90.rotate({1, 0, 0}));
    check_vec(composed, stepwise.x, stepwise.y, stepwise.z);
    check_vec(composed, 0, 0, -1);
    // The conjugate undoes the rotation.
    check_quat(yaw90 * yaw90.conjugate(), identity);
    check_vec(yaw90.conjugate().rotate(yaw90.rotate({0.3, -0.4, 0.5})), 0.3, -0.4, 0.5);
}

TEST(quaternion, normalisation_and_canonical_sign) {
    const Quaternion scaled{2, 0, 0, 2};
    CHECK_NEAR(scaled.norm(), std::sqrt(8.0), 1e-12);
    check_quat(scaled.normalized(), axis_angle(0, 0, 1, 90));
    check_quat(Quaternion{0, 0, 0, 0}.normalized(), Quaternion{});
    const Quaternion negative{-0.5, 0.5, -0.5, 0.5};
    check_quat(negative.canonical(), Quaternion{0.5, -0.5, 0.5, -0.5});
    check_quat(Quaternion{0.5, 0.5, 0.5, 0.5}.canonical(), Quaternion{0.5, 0.5, 0.5, 0.5});
}

TEST(quaternion, euler_angles) {
    EulerAngles e = axis_angle(1, 0, 0, 30).euler();
    CHECK_NEAR(e.roll_deg, 30, 1e-9);
    CHECK_NEAR(e.pitch_deg, 0, 1e-9);
    CHECK_NEAR(e.yaw_deg, 0, 1e-9);
    e = axis_angle(0, 1, 0, -40).euler();
    CHECK_NEAR(e.pitch_deg, -40, 1e-9);
    e = axis_angle(0, 0, 1, 135).euler();
    CHECK_NEAR(e.yaw_deg, 135, 1e-9);
    // Z-Y-X composition: yaw 50, then pitch 20, then roll -10.
    const Quaternion q =
        axis_angle(0, 0, 1, 50) * axis_angle(0, 1, 0, 20) * axis_angle(1, 0, 0, -10);
    e = q.euler();
    CHECK_NEAR(e.yaw_deg, 50, 1e-9);
    CHECK_NEAR(e.pitch_deg, 20, 1e-9);
    CHECK_NEAR(e.roll_deg, -10, 1e-9);
    // Straight up: pitch saturates instead of producing NaN.
    e = axis_angle(0, 1, 0, 90).euler();
    CHECK_NEAR(e.pitch_deg, 90, 1e-6);
}

TEST(quaternion, tare_full_makes_the_current_pose_identity) {
    const Quaternion reference =
        axis_angle(0, 0, 1, 70) * axis_angle(0, 1, 0, 15) * axis_angle(1, 0, 0, 25);
    Tare tare;
    CHECK(!tare.active());
    check_quat(tare.apply(reference), reference);  // pass-through until zeroed
    tare.zero(reference);
    CHECK(tare.active());
    check_quat(tare.apply(reference), Quaternion{});
    // A further rotation applied in the sensor frame is reported as itself.
    const Quaternion extra = axis_angle(1, 0, 0, 40);
    check_quat(tare.apply(reference * extra), extra);
    // The result always has w >= 0.
    const Quaternion flipped = axis_angle(0, 0, 1, 250);
    CHECK(tare.apply(reference * flipped).w >= 0.0);
    tare.clear();
    CHECK(!tare.active());
    check_quat(tare.apply(reference), reference);
}

TEST(quaternion, tare_heading_keeps_tilt) {
    const Quaternion pose =
        axis_angle(0, 0, 1, 70) * axis_angle(0, 1, 0, 15) * axis_angle(1, 0, 0, 25);
    Tare tare;
    tare.zero(pose, ZeroMode::Heading);
    EulerAngles e = tare.apply(pose).euler();
    CHECK_NEAR(e.yaw_deg, 0, 1e-9);
    CHECK_NEAR(e.pitch_deg, 15, 1e-9);
    CHECK_NEAR(e.roll_deg, 25, 1e-9);
    // Gravity stays where it was: the reference frame is still Z-up.
    const Vec3 up_before = pose.conjugate().rotate({0, 0, 1});
    const Vec3 up_after = tare.apply(pose).conjugate().rotate({0, 0, 1});
    check_vec(up_after, up_before.x, up_before.y, up_before.z);
    // Turning a further 30 degrees about the vertical reads as yaw 30.
    e = tare.apply(axis_angle(0, 0, 1, 30) * pose).euler();
    CHECK_NEAR(e.yaw_deg, 30, 1e-9);
    CHECK_NEAR(e.pitch_deg, 15, 1e-9);
}
