#include "Application/Runtime/DelayedTaskRunner.hpp"
#include "Application/Runtime/TaskScheduler.hpp"

DelayedTaskRunner::DelayedTaskRunner(std::shared_ptr<TaskScheduler> task_scheduler)
    : _task_scheduler(std::move(task_scheduler))
{
    if (!_task_scheduler) {
        throw std::runtime_error("DelayedTaskRunner requires a TaskScheduler");
    }
    _timer_thread = std::thread(&DelayedTaskRunner::timer_loop, this);
    LOG_INFO("[DelayedTaskRunner] DelayedTaskRunner initialized successfully");
}

DelayedTaskRunner::~DelayedTaskRunner()
{
    stop();
}

void DelayedTaskRunner::run_after(std::chrono::milliseconds delay, std::function<void()> task)
{
    if (!task) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (!_running) {
            LOG_WARNING("[DelayedTaskRunner] Runner is stopped. Discarding delayed task.");
            return;
        }
        _queue.push(ScheduledEntry{
            std::chrono::steady_clock::now() + delay,
            _next_sequence++,
            std::move(task)
        });
    }
    // 先頭(最も早い予約)が変わった可能性があるため、待機中のタイマーを起こして待ち時間を再計算させる
    _cv.notify_one();
}

void DelayedTaskRunner::stop()
{
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (!_running) {
            return;
        }
        _running = false;
        // 未実行の予約を破棄する(タスクが保持している依存オブジェクトもここで解放される)
        _queue = decltype(_queue)();
    }
    _cv.notify_all();
    if (_timer_thread.joinable() && _timer_thread.get_id() != std::this_thread::get_id()) {
        _timer_thread.join();
    }
}

size_t DelayedTaskRunner::pending_count() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    return _queue.size();
}

void DelayedTaskRunner::timer_loop()
{
    std::unique_lock<std::mutex> lock(_mutex);
    while (_running) {
        if (_queue.empty()) {
            _cv.wait(lock, [this]() { return !_running || !_queue.empty(); });
            continue;
        }

        const auto next_due = _queue.top().due;
        if (std::chrono::steady_clock::now() < next_due) {
            // 新しい予約やstop()で起こされたら、先頭を見直す
            _cv.wait_until(lock, next_due);
            continue;
        }

        // priority_queue::top()はconst参照のため、タスクを取り出すためにconst_castでmoveする
        auto task = std::move(const_cast<ScheduledEntry&>(_queue.top()).task);
        _queue.pop();

        // TaskSchedulerへの投入はロックを外して行う(投入先からrun_afterが呼ばれてもデッドロックしない)
        lock.unlock();
        try {
            _task_scheduler->schedule_task(
                TaskPriority::HIGH,
                TaskCategory::CHAT_PROCESSING,
                "Delayed task",
                std::move(task)
            );
        } catch (const std::exception& e) {
            LOG_ERROR("[DelayedTaskRunner] Failed to dispatch delayed task: {}", e.what());
        }
        lock.lock();
    }
    LOG_INFO("[DelayedTaskRunner] Timer loop stopped");
}
