#include <gtest/gtest.h>
#include "database/DatabaseJobQueue.hpp"
#include "database/ReadModel.hpp"
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

using database::DatabaseJobQueue;
using Priority = DatabaseJobQueue::Priority;

namespace {
    // Releases the gated job when the drain watchdog flushes its warning.
    struct DrainWarning : std::stringbuf {
        explicit DrainWarning(std::promise<void>& release) : release(release) {}
        int sync() override {
            if (!released) {
                released = true;
                release.set_value();
            }
            return 0;
        }
        std::promise<void>& release;
        bool released = false;
    };
}

TEST(DatabaseJobQueueTest, PreservesPriorityAndFifoWhileCoalescingPendingJobs) {
    DatabaseJobQueue queue;
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::vector<int> executed;
    bool rejectedDuringStop = false;
    ASSERT_TRUE(queue.Enqueue([&] {
        entered.set_value();
        gate.wait();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        do {
            rejectedDuringStop = !queue.Enqueue([] {}, Priority::Coalescable, "stop-probe");
            if (rejectedDuringStop) break;
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
    }));
    entered.get_future().wait();
    EXPECT_TRUE(queue.Enqueue([&] { executed.push_back(1); }));
    EXPECT_TRUE(queue.Enqueue([&] { executed.push_back(2); }, Priority::Coalescable, "refresh"));
    EXPECT_TRUE(queue.Enqueue([&] { executed.push_back(99); }, Priority::Coalescable, "refresh"));
    EXPECT_TRUE(queue.Enqueue([&] { executed.push_back(3); }, Priority::Critical));
    EXPECT_TRUE(queue.Enqueue([&] { executed.push_back(4); }, Priority::Critical));
    EXPECT_TRUE(queue.Enqueue([&] { executed.push_back(5); }));
    release.set_value();
    const auto start = std::chrono::steady_clock::now();
    queue.StopAndDrain();
    RecordProperty("stop_us", std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - start)
                                  .count());
    EXPECT_EQ(executed, (std::vector<int>{3, 4, 1, 2, 5}));
    EXPECT_TRUE(rejectedDuringStop);
    EXPECT_FALSE(queue.Enqueue([] {}));
    queue.StopAndDrain();
    EXPECT_FALSE(queue.Enqueue([] {}, Priority::Critical));
}

TEST(DatabaseJobQueueTest, RunningCoalescableJobCanBeQueuedAgain) {
    DatabaseJobQueue queue;
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future().share();
    int runs = 0;
    ASSERT_TRUE(queue.Enqueue([&] { ++runs; entered.set_value(); gate.wait(); }, Priority::Coalescable, "refresh"));
    entered.get_future().wait();
    EXPECT_TRUE(queue.Enqueue([&] { ++runs; }, Priority::Coalescable, "refresh"));
    EXPECT_TRUE(queue.Enqueue([&] { runs += 100; }, Priority::Coalescable, "refresh"));
    release.set_value();
    queue.StopAndDrain();
    EXPECT_EQ(runs, 2);
}

TEST(DatabaseJobQueueTest, OverloadPreservesCriticalWritesAndWorkerSurvivesExceptions) {
    DatabaseJobQueue queue;
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future().share();
    int runs = 0;
    ASSERT_TRUE(queue.Enqueue([&] { entered.set_value(); gate.wait(); }));
    entered.get_future().wait();
    for (int i = 0; i < 101; ++i)
        EXPECT_TRUE(queue.Enqueue([&] { ++runs; }));
    EXPECT_FALSE(queue.Enqueue([&] { runs += 1000; }, Priority::Coalescable, "overflow"));
    EXPECT_TRUE(queue.Enqueue([] { throw std::runtime_error("test job"); }, Priority::Critical));
    EXPECT_TRUE(queue.Enqueue([&] { ++runs; }, Priority::Critical));
    release.set_value();
    queue.StopAndDrain();
    EXPECT_EQ(runs, 102);
}

TEST(DatabaseJobQueueTest, DrainWarnsWithoutAbandoningPendingWrites) {
    using namespace std::chrono_literals;
    DatabaseJobQueue queue;
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future().share();
    int committed = 0;
    ASSERT_TRUE(queue.Enqueue([&] {
        entered.set_value();
        gate.wait();
        ++committed;
    },
                              Priority::Critical));
    entered.get_future().wait();
    EXPECT_TRUE(queue.Enqueue([&] { ++committed; }, Priority::Critical));

    DrainWarning warning(release);
    auto* previous = std::cerr.rdbuf(&warning);
    queue.StopAndDrain(0ms);
    std::cerr.rdbuf(previous);
    EXPECT_NE(warning.str().find("Writer is still draining"), std::string::npos);
    EXPECT_EQ(committed, 2);
}

TEST(DatabaseJobQueueTest, DrainWarnsDuringReadModelLoadAndPreservesPendingWrites) {
    using namespace std::chrono_literals;
    DatabaseJobQueue queue;
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future().share();
    int committed = 0;
    database::ReadModel<int, int> model(queue, "shutdown-read", [&](int key) {
        entered.set_value();
        EXPECT_EQ(gate.wait_for(3s), std::future_status::ready);
        return key * 10;
    });
    EXPECT_EQ(model.Use(4).state, database::ReadState::Loading);
    EXPECT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(queue.Enqueue([&] { ++committed; }, Priority::Critical));
    EXPECT_TRUE(queue.Enqueue([&] { ++committed; }, Priority::Critical));
    queue.SuppressRefreshes();
    model.InvalidateAll();

    DrainWarning warning(release);
    auto* previous = std::cerr.rdbuf(&warning);
    queue.StopAndDrain(0ms);
    std::cerr.rdbuf(previous);
    EXPECT_NE(warning.str().find("Writer is still draining"), std::string::npos);
    EXPECT_EQ(committed, 2);
    const auto loaded = model.Read();
    EXPECT_EQ(loaded.state, database::ReadState::Ready);
    ASSERT_TRUE(loaded.value);
    EXPECT_EQ(*loaded.value, 40);
}
