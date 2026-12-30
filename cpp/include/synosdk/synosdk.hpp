// SPDX-License-Identifier: Apache-2.0
//
// synosdk: C++17 SDK for the SynoRing smart ring.
//
//   #include <synosdk/synosdk.hpp>
//
//   auto ring = synosdk::Ring::connect();
//   auto imu = ring.stream_imu();
//   if (auto s = imu.latest()) { /* s->accel_g, s->gyro_dps, s->t_dev_us */ }
#pragma once

#include "synosdk/clock.hpp"
#include "synosdk/codec.hpp"
#include "synosdk/diagnostics.hpp"
#include "synosdk/errors.hpp"
#include "synosdk/logging.hpp"
#include "synosdk/quaternion.hpp"
#include "synosdk/ring.hpp"
#include "synosdk/transport.hpp"
#include "synosdk/types.hpp"
#include "synosdk/version.hpp"
