#pragma once

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon::ultra {

// The owner thread alone mutates this collection. The inference callback can
// execute concurrently. A task may outlive its initiating tool call, never its
// enclosing run or the lifetime lease on the underlying model.
template <class Result>
class AsyncTasks {
public:
    struct Task {
        int id;
        std::future<Result> future;
    };

    explicit AsyncTasks(int limit, std::atomic<bool>& cancel)
        : limit_(limit), cancel_(cancel) {}
    AsyncTasks(const AsyncTasks&) = delete;
    AsyncTasks& operator=(const AsyncTasks&) = delete;

    ~AsyncTasks() {
        cancel_.store(true);
        for (auto& task : tasks_) {
            if (task.future.valid()) task.future.wait();
        }
    }

    int available() const { return limit_ - static_cast<int>(tasks_.size()); }
    int active() const { return static_cast<int>(tasks_.size()); }

    template <class Fn>
    void start(int id, Fn&& fn) {
        if (available() <= 0) throw std::logic_error("No free Ultra worker slot");
        // Reserve storage before spawning: if allocation fails there is no
        // untracked live future. Capacity is at most three for this feature.
        tasks_.reserve(tasks_.size() + 1);
        tasks_.push_back(Task{id, std::async(std::launch::async, std::forward<Fn>(fn))});
    }

    template <class Consumer>
    void reap(Consumer&& consume) {
        for (auto it = tasks_.begin(); it != tasks_.end();) {
            if (it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
                ++it;
                continue;
            }
            const int id = it->id;
            // Remove the future before user callbacks, including callbacks that
            // throw due to a disconnected client.
            auto future = std::move(it->future);
            it = tasks_.erase(it);
            consume(id, future.get());
        }
    }

private:
    const int limit_;
    std::atomic<bool>& cancel_;
    std::vector<Task> tasks_;
};

} // namespace lemon::ultra
