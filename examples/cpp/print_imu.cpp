// SPDX-License-Identifier: Apache-2.0
//
// Print live IMU samples from the first ring in range.
//
//     print_imu              any ring in range
//     print_imu <serial>     the ring with this serial number
//
// Stop with Ctrl-C.
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <exception>

#include <synosdk/synosdk.hpp>

namespace {

std::atomic<bool> stop_requested{false};

void on_signal(int) { stop_requested = true; }

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, on_signal);
    try {
        synosdk::ConnectOptions options;
        if (argc > 1) {
            options.serial = argv[1];
        }
        synosdk::Ring ring = synosdk::Ring::connect(options);

        const synosdk::DeviceInfo info = ring.info();
        std::printf("Connected to %s (serial %s, firmware %s, protocol %s)\n",
                    info.name.c_str(), info.serial.c_str(), info.fw_version.c_str(),
                    synosdk::format_protocol_version(info.proto_version).c_str());

        ring.on_connection([](const synosdk::ConnectionEvent& event) {
            using Kind = synosdk::ConnectionEvent::Kind;
            if (event.kind == Kind::Disconnected) {
                std::fprintf(stderr, "link lost (%s), reconnecting\n", event.reason.c_str());
            } else if (event.kind == Kind::Connected) {
                std::fprintf(stderr, "reconnected\n");
            }
        });

        synosdk::StreamOptions stream;
        stream.profile = synosdk::Profile::Realtime;
        stream.odr_hz = 240;
        stream.orientation = info.capabilities.orientation;
        synosdk::ImuStream imu = ring.stream_imu(stream);

        // Every batch in order. A control loop that only wants the newest
        // sample would call imu.latest() instead.
        synosdk::ImuBatch batch;
        while (!stop_requested) {
            if (!imu.pop(batch, std::chrono::milliseconds(200))) {
                if (!imu.active()) {
                    break;
                }
                continue;
            }
            for (const synosdk::ImuSample& s : batch.samples) {
                std::printf("accel %+.3f %+.3f %+.3f g   gyro %+8.2f %+8.2f %+8.2f dps",
                            s.accel_g.x, s.accel_g.y, s.accel_g.z, s.gyro_dps.x, s.gyro_dps.y,
                            s.gyro_dps.z);
                if (s.orientation) {
                    const synosdk::EulerAngles e = s.orientation->euler();
                    std::printf("   roll %+7.1f pitch %+7.1f yaw %+7.1f deg", e.roll_deg,
                                e.pitch_deg, e.yaw_deg);
                }
                std::printf("\n");
            }
        }

        const synosdk::StreamStats stats = imu.stats();
        std::fprintf(stderr, "%.1f samples/s, %llu batches lost on air, %llu dropped on host\n",
                     stats.rate_hz, static_cast<unsigned long long>(stats.drops),
                     static_cast<unsigned long long>(stats.queue_overflow));
        // Leaving the scope stops the stream and closes the connection.
    } catch (const synosdk::Error& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
    return 0;
}
