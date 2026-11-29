#ifndef DELAYEDTASKRUNNER_HPP
#define DELAYEDTASKRUNNER_HPP

#include "Utils/common.hpp"
#include "Application/Interfaces/IDelayedTaskRunner.hpp"

#include <condition_variable>
#include <queue>

class TaskScheduler;

/**
 * @brief IDelayedTaskRunnerの実装
 *
 * 待ち時間の管理だけを専用のタイマースレッド1本で行い、時刻になったタスクは
 * TaskScheduler(realtimeプール)へ渡して実行する。タイマースレッド自身は
 * タスクを実行しないため、重いタスクがあっても他の予約の実行時刻はずれない。
 */
class DelayedTaskRunner : public IDelayedTaskRunner {
public:
    explicit DelayedTaskRunner(std::shared_ptr<TaskScheduler> task_scheduler);
    ~DelayedTaskRunner() override;

    DelayedTaskRunner(const DelayedTaskRunner&) = delete;
    DelayedTaskRunner& operator=(const DelayedTaskRunner&) = delete;

    void run_after(std::chrono::milliseconds delay, std::function<void()> task) override;

    // タイマースレッドを停止する。未実行の予約は破棄する(デストラクタからも呼ばれる)
    void stop();

    // 未実行の予約数(監視・テスト用)
    size_t pending_count() const;

private:
    struct ScheduledEntry {
        std::chrono::steady_clock::time_point due;
        uint64_t sequence; // 同時刻の予約を登録順に実行するための連番
        std::function<void()> task;
    };
    // priority_queueで実行時刻が早いものを先頭にするための比較
    struct LaterFirst {
        bool operator()(const ScheduledEntry& a, const ScheduledEntry& b) const {
            if (a.due != b.due) {
                return a.due > b.due;
            }
            return a.sequence > b.sequence;
        }
    };

    void timer_loop();

    std::shared_ptr<TaskScheduler> _task_scheduler;
    std::priority_queue<ScheduledEntry, std::vector<ScheduledEntry>, LaterFirst> _queue;
    mutable std::mutex _mutex;
    std::condition_variable _cv;
    uint64_t _next_sequence{0};
    bool _running{true};
    std::thread _timer_thread;
};

#endif // DELAYEDTASKRUNNER_HPP
