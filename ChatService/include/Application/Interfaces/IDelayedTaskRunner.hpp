#ifndef IDELAYEDTASKRUNNER_HPP
#define IDELAYEDTASKRUNNER_HPP

#include <chrono>
#include <functional>

/**
 * @brief 指定時間後にタスクを実行する仕組みの抽象インターフェース
 *
 * 再送の待機などでワーカースレッドをsleepで塞がないよう、
 * 「いつ実行するか」の管理をUseCaseから切り離す。
 */
class IDelayedTaskRunner {
public:
    virtual ~IDelayedTaskRunner() = default;

    /**
     * @brief delay経過後にtaskを実行するよう予約する(呼び出し元はすぐに戻る)
     * @param delay 実行までの待ち時間
     * @param task 実行する処理
     */
    virtual void run_after(std::chrono::milliseconds delay, std::function<void()> task) = 0;
};

#endif // IDELAYEDTASKRUNNER_HPP
