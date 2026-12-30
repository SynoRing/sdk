// SPDX-License-Identifier: Apache-2.0
//
// The bounded queue behind ImuStream::pop / latest, and stream statistics.
#include <chrono>
#include <thread>

#include "bounded_queue.hpp"
#include "harness.hpp"
#include "stats.hpp"
#include "synosdk/errors.hpp"

using synosdk::detail::BoundedQueue;
using synosdk::detail::Statistics;
using namespace std::chrono_literals;

TEST(queue, fifo_order_and_timeout) {
    BoundedQueue<int> q(4);
    int value = -1;
    CHECK(!q.pop(value, 0ms));
    CHECK_EQ(value, -1);
    CHECK(q.push(1));
    CHECK(q.push(2));
    CHECK(q.push(3));
    CHECK_EQ(q.size(), 3u);
    CHECK(q.pop(value, 0ms));
    CHECK_EQ(value, 1);
    CHECK(q.pop(value, 0ms));
    CHECK_EQ(value, 2);
    CHECK(q.pop(value, 0ms));
    CHECK_EQ(value, 3);
    const auto start = std::chrono::steady_clock::now();
    CHECK(!q.pop(value, 30ms));
    CHECK(std::chrono::steady_clock::now() - start >= 25ms);
    CHECK_EQ(q.dropped(), 0ull);
}

TEST(queue, overflow_drops_oldest_and_counts) {
    BoundedQueue<int> q(3);
    for (int i = 1; i <= 10; ++i) {
        CHECK(q.push(i));
    }
    CHECK_EQ(q.size(), 3u);
    CHECK_EQ(q.dropped(), 7ull);  // Nothing is lost without being counted.
    int value = 0;
    for (int expected : {8, 9, 10}) {
        CHECK(q.pop(value, 0ms));
        CHECK_EQ(value, expected);
    }
    CHECK(!q.pop(value, 0ms));
    // Room again: no further drops.
    CHECK(q.push(11));
    CHECK_EQ(q.dropped(), 7ull);
    // A capacity of zero is treated as one.
    BoundedQueue<int> one(0);
    CHECK_EQ(one.capacity(), 1u);
    one.push(1);
    one.push(2);
    CHECK_EQ(one.dropped(), 1ull);
    CHECK(one.pop(value, 0ms));
    CHECK_EQ(value, 2);
}

TEST(queue, latest_is_independent_of_the_queue) {
    BoundedQueue<int, std::string> q(2);
    CHECK(!q.latest().has_value());
    q.set_latest("a");
    q.push(1);
    q.set_latest("b");
    q.push(2);
    q.set_latest("c");
    q.push(3);  // drops 1
    CHECK_EQ(q.latest().value(), std::string("c"));
    int value = 0;
    CHECK(q.pop(value, 0ms));
    CHECK(q.pop(value, 0ms));
    // Reading or draining the queue does not consume the latest value...
    CHECK_EQ(q.latest().value(), std::string("c"));
    CHECK_EQ(q.latest().value(), std::string("c"));
    // ...and closing the queue keeps it readable.
    q.close();
    CHECK_EQ(q.latest().value(), std::string("c"));
}

TEST(queue, close_drains_then_ends) {
    BoundedQueue<int> q(4);
    q.push(1);
    q.push(2);
    q.close();
    CHECK(q.closed());
    CHECK(!q.push(3));  // refused, and not counted as an overflow
    CHECK_EQ(q.dropped(), 0ull);
    int value = 0;
    CHECK(q.pop(value, 0ms));
    CHECK_EQ(value, 1);
    CHECK(q.pop(value, 0ms));
    CHECK_EQ(value, 2);
    const auto start = std::chrono::steady_clock::now();
    CHECK(!q.pop(value, 5s));  // closed: returns at once instead of waiting
    CHECK(std::chrono::steady_clock::now() - start < 1s);
}

TEST(queue, close_with_error_is_raised_after_draining) {
    BoundedQueue<int> q(4);
    q.push(1);
    q.close(std::make_exception_ptr(synosdk::Disconnected("Connection ended.")));
    q.close(std::make_exception_ptr(synosdk::Timeout("ignored: first close wins")));
    int value = 0;
    CHECK(q.pop(value, 0ms));
    CHECK_EQ(value, 1);
    CHECK_THROWS(q.pop(value, 0ms), synosdk::Disconnected);
    CHECK_THROWS(q.pop(value, 0ms), synosdk::Disconnected);  // stays terminal
}

TEST(queue, pop_wakes_on_push_and_on_close) {
    BoundedQueue<int> q(4);
    int value = 0;
    std::thread producer([&q] {
        std::this_thread::sleep_for(20ms);
        q.push(42);
    });
    const auto start = std::chrono::steady_clock::now();
    CHECK(q.pop(value, 5s));
    CHECK_EQ(value, 42);
    CHECK(std::chrono::steady_clock::now() - start < 2s);
    producer.join();

    std::thread closer([&q] {
        std::this_thread::sleep_for(20ms);
        q.close();
    });
    CHECK(!q.pop(value, 5s));
    CHECK(std::chrono::steady_clock::now() - start < 4s);
    closer.join();
}

TEST(queue, concurrent_producers_lose_nothing_uncounted) {
    BoundedQueue<int> q(8);
    static constexpr int per_thread = 2000;
    std::vector<std::thread> producers;
    for (int t = 0; t < 4; ++t) {
        producers.emplace_back([&q] {
            for (int i = 0; i < per_thread; ++i) {
                q.push(i);
            }
        });
    }
    std::uint64_t popped = 0;
    int value = 0;
    std::thread consumer([&] {
        while (q.pop(value, 200ms)) {
            ++popped;
        }
    });
    for (auto& p : producers) {
        p.join();
    }
    q.close();
    consumer.join();
    CHECK_EQ(popped + q.dropped(), static_cast<std::uint64_t>(4 * per_thread));
}

// --- statistics -------------------------------------------------------------

namespace {

synosdk::ImuBatch batch(std::uint32_t seq, bool boundary, std::size_t samples, double t_host) {
    synosdk::ImuBatch b;
    b.seq = seq;
    b.stream_boundary = boundary;
    b.samples.resize(samples);
    for (auto& s : b.samples) {
        s.t_host = t_host;
    }
    return b;
}

}  // namespace

TEST(queue, statistics_count_sequence_gaps_as_drops) {
    Statistics stats;
    stats.add(batch(10, true, 2, 99.990), 100.000, 0.00);
    stats.add(batch(11, false, 2, 99.995), 100.010, 0.01);
    stats.add(batch(14, false, 2, 100.000), 100.020, 0.02);  // 12 and 13 missing
    stats.add(batch(14, false, 2, 100.000), 100.030, 0.03);  // repeat: not a loss
    stats.add(batch(13, false, 2, 100.000), 100.040, 0.04);  // reordered: not a loss
    synosdk::StreamStats s = stats.snapshot(5);
    CHECK_EQ(s.drops, 2ull);
    CHECK_EQ(s.boundaries, 1ull);
    CHECK_EQ(s.queue_overflow, 5ull);
    // 8 samples after the first batch over 0.04 s.
    CHECK_NEAR(s.rate_hz, 200.0, 1e-6);
    CHECK_NEAR(s.latency_ms.p50, 20.0, 1e-6);
    CHECK_NEAR(s.latency_ms.p99, 40.0, 1e-6);

    // A boundary resets the expectation: the gap before it is not loss.
    stats.add(batch(500, true, 1, 100.0), 100.05, 0.05);
    stats.add(batch(501, false, 1, 100.0), 100.06, 0.06);
    s = stats.snapshot(0);
    CHECK_EQ(s.drops, 2ull);
    CHECK_EQ(s.boundaries, 2ull);
}

TEST(queue, statistics_handle_sequence_wraparound) {
    Statistics stats;
    stats.add(batch(0xfffffffeu, false, 1, 0.0), 0.0, 0.0);
    stats.add(batch(0xffffffffu, false, 1, 0.0), 0.0, 0.1);
    stats.add(batch(0u, false, 1, 0.0), 0.0, 0.2);  // wraps without loss
    stats.add(batch(2u, false, 1, 0.0), 0.0, 0.3);  // one missing
    CHECK_EQ(stats.snapshot(0).drops, 1ull);
    Statistics empty;
    const synosdk::StreamStats s = empty.snapshot(0);
    CHECK_EQ(s.rate_hz, 0.0);
    CHECK_EQ(s.latency_ms.p50, 0.0);
}
