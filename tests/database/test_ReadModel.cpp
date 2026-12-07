#include <gtest/gtest.h>

#include "../TestWait.hpp"
#include "database/ReadModel.hpp"

#include <atomic>
#include <future>
#include <stdexcept>
#include <vector>

namespace {
    using namespace std::chrono_literals;
    using database::ReadState;
    using Model = database::ReadModel<int, int>;

    struct Gate {
        std::promise<void> entered;
        std::future<void> started = entered.get_future();
        TestReleaseGate release;

        void Pause() {
            entered.set_value();
            release.Wait();
        }
    };

    std::atomic<Model::Clock::duration::rep> testTicks{0};

    Model::Clock::time_point TestNow() noexcept {
        return Model::Clock::time_point{Model::Clock::duration{testTicks.load()}};
    }

    class ReadModelTest : public ::testing::Test {
      protected:
        void TearDown() override {
            queue.StopAndDrain();
        }

        void Start(std::function<int(const int&)> load) {
            model.emplace(queue, "test", std::move(load), TestNow);
        }

        void Flush() {
            auto marker = std::make_shared<std::promise<void>>();
            auto done = marker->get_future();
            ASSERT_TRUE(queue.Enqueue([marker] { marker->set_value(); }));
            ASSERT_EQ(done.wait_for(3s), std::future_status::ready);
        }

        database::DatabaseJobQueue queue;
        std::optional<Model> model;
    };
}

TEST_F(ReadModelTest, RunningLoadCannotPublishAfterTwoKeyChanges) {
    auto before = std::make_shared<Gate>();
    auto after = std::make_shared<Gate>();
    Start([before, after](int key) {
        (key == 1 ? before : after)->Pause();
        return key * 10;
    });
    const auto a = model->Use(1);
    const bool started = before->started.wait_for(3s) == std::future_status::ready;
    const auto b = model->Use(2);
    const auto c = model->Use(3);
    EXPECT_TRUE(before->release.Release()) << "Initial key read gate timed out after 10 seconds";
    const bool latestStarted = after->started.wait_for(3s) == std::future_status::ready;
    const auto during = model->Read();
    EXPECT_TRUE(after->release.Release()) << "Latest key read gate timed out after 10 seconds";
    ASSERT_TRUE(started && latestStarted);
    EXPECT_EQ(a.state, ReadState::Loading);
    EXPECT_EQ(b.revision, a.revision + 1);
    EXPECT_EQ(c.revision, b.revision + 1);
    EXPECT_EQ(during.revision, c.revision);
    EXPECT_EQ(during.state, ReadState::Loading);
    EXPECT_FALSE(during.value);
    Flush();
    const auto ready = model->Read();
    EXPECT_EQ(ready.state, ReadState::Ready);
    EXPECT_EQ(ready.revision, c.revision + 1);
    ASSERT_TRUE(ready.value);
    EXPECT_EQ(*ready.value, 30);
}

TEST_F(ReadModelTest, InvalidationDuringLoadDiscardsResultAndKeepsPreviousValue) {
    auto first = std::make_shared<Gate>();
    auto second = std::make_shared<Gate>();
    auto calls = std::make_shared<int>(0);
    Start([first, second, calls](int key) {
        if (key == 1) {
            if (++*calls == 2) first->Pause();
            if (*calls == 3) second->Pause();
        }
        return key * 10 + *calls;
    });
    const auto idle = model->Read();
    const auto initial = model->Use(1);
    Flush();
    const auto ready = model->Read();
    EXPECT_EQ(idle.state, ReadState::Idle);
    EXPECT_EQ(initial.revision, idle.revision + 1);
    ASSERT_TRUE(ready.value);
    EXPECT_EQ(*ready.value, 11);
    EXPECT_EQ(ready.revision, initial.revision + 1);
    model->Invalidate(2);
    EXPECT_EQ(model->Read().revision, ready.revision);
    model->Invalidate(1);
    const bool started = first->started.wait_for(3s) == std::future_status::ready;
    const auto loading = model->Read();
    model->InvalidateAll();
    EXPECT_TRUE(first->release.Release()) << "First invalidation read gate timed out after 10 seconds";
    const bool restarted = second->started.wait_for(3s) == std::future_status::ready;
    const auto stillLoading = model->Read();
    EXPECT_TRUE(second->release.Release()) << "Second invalidation read gate timed out after 10 seconds";
    ASSERT_TRUE(started && restarted);
    EXPECT_EQ(loading.state, ReadState::Loading);
    EXPECT_EQ(loading.value, ready.value);
    EXPECT_EQ(loading.revision, ready.revision + 1);
    EXPECT_EQ(stillLoading.value, ready.value);
    EXPECT_EQ(stillLoading.revision, loading.revision);
    Flush();
    const auto refreshed = model->Read();
    EXPECT_EQ(refreshed.state, ReadState::Ready);
    EXPECT_EQ(refreshed.revision, loading.revision + 1);
    ASSERT_TRUE(refreshed.value);
    EXPECT_EQ(*refreshed.value, 13);
    const auto switched = model->Use(2);
    EXPECT_EQ(switched.state, ReadState::Loading);
    EXPECT_FALSE(switched.value);
    EXPECT_EQ(switched.revision, refreshed.revision + 1);
}

TEST_F(ReadModelTest, CoalescedJobLoadsTheKeySelectedAfterEnqueue) {
    auto gate = std::make_shared<Gate>();
    auto loaded = std::make_shared<std::vector<int>>();
    Start([loaded](int key) {
        loaded->push_back(key);
        return key;
    });
    ASSERT_TRUE(queue.Enqueue([gate] { gate->Pause(); }));
    const bool started = gate->started.wait_for(3s) == std::future_status::ready;
    const auto a = model->Use(1);
    EXPECT_EQ(model->Use(1).revision, a.revision);
    model->Invalidate(1);
    const auto b = model->Use(2);
    EXPECT_TRUE(gate->release.Release()) << "Coalesced read gate timed out after 10 seconds";
    ASSERT_TRUE(started);
    Flush();
    const auto ready = model->Read();
    EXPECT_EQ(ready.state, ReadState::Ready);
    ASSERT_TRUE(ready.value);
    EXPECT_EQ(*ready.value, 2);
    EXPECT_EQ(*loaded, (std::vector{2}));
    EXPECT_EQ(ready.revision, b.revision + 1);
}

TEST_F(ReadModelTest, QueueRejectionRetriesOnlyAfterBackoff) {
    auto gate = std::make_shared<Gate>();
    auto lastFiller = std::make_shared<std::promise<void>>();
    auto drained = lastFiller->get_future();
    testTicks.store(0);
    Start([](int key) { return key; });
    ASSERT_TRUE(queue.Enqueue([gate] { gate->Pause(); }));
    const bool started = gate->started.wait_for(3s) == std::future_status::ready;
    for (int i = 0; i < 100; ++i)
        EXPECT_TRUE(queue.Enqueue([] {}));
    EXPECT_TRUE(queue.Enqueue([lastFiller] { lastFiller->set_value(); }));
    const auto failed = model->Use(17);
    EXPECT_TRUE(gate->release.Release()) << "Queue rejection read gate timed out after 10 seconds";
    ASSERT_TRUE(started);
    ASSERT_EQ(drained.wait_for(3s), std::future_status::ready);
    EXPECT_EQ(failed.state, ReadState::Failed);
    EXPECT_EQ(failed.revision, 2u);
    EXPECT_FALSE(failed.value);
    EXPECT_EQ(model->Use(17).revision, failed.revision);
    testTicks.store(std::chrono::duration_cast<Model::Clock::duration>(1s).count());
    const auto retry = model->Use(17);
    EXPECT_EQ(retry.state, ReadState::Loading);
    EXPECT_EQ(retry.revision, failed.revision + 1);
    Flush();
    const auto ready = model->Read();
    EXPECT_EQ(ready.state, ReadState::Ready);
    EXPECT_EQ(ready.revision, retry.revision + 1);
    ASSERT_TRUE(ready.value);
    EXPECT_EQ(*ready.value, 17);
}

TEST_F(ReadModelTest, RepeatedFailuresDoubleBackoffUntilSuccessResetsIt) {
    auto failing = std::make_shared<std::atomic<bool>>(true);
    const auto at = [](std::chrono::milliseconds ms) {
        testTicks.store(std::chrono::duration_cast<Model::Clock::duration>(ms).count());
    };
    at(0ms);
    Start([failing](int key) {
        if (failing->load()) throw std::runtime_error("query failed");
        return key;
    });
    model->Use(5);
    Flush();
    EXPECT_EQ(model->Read().state, ReadState::Failed);

    at(249ms);
    EXPECT_EQ(model->Use(5).state, ReadState::Failed);
    at(250ms);
    EXPECT_EQ(model->Use(5).state, ReadState::Loading);
    Flush();
    const auto second = model->Read();
    EXPECT_EQ(second.state, ReadState::Failed);

    at(749ms);
    EXPECT_EQ(model->Use(5).revision, second.revision);
    at(750ms);
    failing->store(false);
    EXPECT_EQ(model->Use(5).state, ReadState::Loading);
    Flush();
    EXPECT_EQ(model->Read().state, ReadState::Ready);

    failing->store(true);
    model->Invalidate(5);
    Flush();
    EXPECT_EQ(model->Read().state, ReadState::Failed);
    at(1000ms);
    EXPECT_EQ(model->Use(5).state, ReadState::Loading);
    Flush();
}
