#include <gtest/gtest.h>
#include <future>
#include <chrono>
#include <mutex>
#include <vector>

#include "Application/Runtime/DelayedTaskRunner.hpp"
#include "Application/Runtime/TaskScheduler.hpp"
#include "ThreadPoolHandler.hpp"

namespace {

class DelayedTaskRunnerTest : public ::testing::Test {
protected:
    void SetUp() override {
        heartbeat_pool = std::make_shared<ThreadPoolHandler>(1);
        realtime_pool = std::make_shared<ThreadPoolHandler>(2);
        background_pool = std::make_shared<ThreadPoolHandler>(1);
        scheduler = std::make_shared<TaskScheduler>(heartbeat_pool, realtime_pool, background_pool);
        runner = std::make_shared<DelayedTaskRunner>(scheduler);
    }

    void TearDown() override {
        runner->stop();
    }

    std::shared_ptr<ThreadPoolHandler> heartbeat_pool;
    std::shared_ptr<ThreadPoolHandler> realtime_pool;
    std::shared_ptr<ThreadPoolHandler> background_pool;
    std::shared_ptr<TaskScheduler> scheduler;
    std::shared_ptr<DelayedTaskRunner> runner;
};

} // namespace

// 予約した処理が、指定した時間が経過してから実行されること
TEST_F(DelayedTaskRunnerTest, TaskRunsAfterDelay)
{
    std::promise<std::chrono::steady_clock::time_point> ran;
    auto future = ran.get_future();
    const auto start = std::chrono::steady_clock::now();

    runner->run_after(std::chrono::milliseconds(100), [&ran]() {
        ran.set_value(std::chrono::steady_clock::now());
    });

    ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_GE(future.get() - start, std::chrono::milliseconds(100));
}

// 後から登録した、より早い予約が先に実行されること
TEST_F(DelayedTaskRunnerTest, EarlierDeadlineRunsFirst)
{
    std::mutex mtx;
    std::vector<int> order;
    std::promise<void> both_ran;
    auto future = both_ran.get_future();

    runner->run_after(std::chrono::milliseconds(300), [&]() {
        std::lock_guard<std::mutex> lock(mtx);
        order.push_back(2);
        both_ran.set_value();
    });
    runner->run_after(std::chrono::milliseconds(50), [&]() {
        std::lock_guard<std::mutex> lock(mtx);
        order.push_back(1);
    });

    ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    std::lock_guard<std::mutex> lock(mtx);
    EXPECT_EQ(order, (std::vector<int>{1, 2}));
}

// 待機中の予約が、呼び出し元のスレッドを止めないこと
TEST_F(DelayedTaskRunnerTest, RunAfterReturnsImmediately)
{
    const auto start = std::chrono::steady_clock::now();
    runner->run_after(std::chrono::seconds(5), []() {});
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(100));
    EXPECT_EQ(runner->pending_count(), 1u);
}

// stop()すると未実行の予約は破棄され、実行されないこと
TEST_F(DelayedTaskRunnerTest, StopDiscardsPendingTasks)
{
    std::atomic<bool> ran{false};
    runner->run_after(std::chrono::milliseconds(200), [&ran]() { ran = true; });

    runner->stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    EXPECT_FALSE(ran.load());
    EXPECT_EQ(runner->pending_count(), 0u);
}
