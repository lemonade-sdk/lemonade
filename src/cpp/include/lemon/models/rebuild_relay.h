#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <utility>

namespace lemon {
namespace models {

class RebuildRelay {
  public:
    void bind_once(std::function<void()> rebuild) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!rebuild_ && !released_) rebuild_ = std::move(rebuild);
    }

    void request() {
        std::function<void()> rebuild;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!rebuild_) return;
            rebuild = rebuild_;
            ++in_flight_;
        }
        struct RequestGuard {
            RebuildRelay& relay;
            ~RequestGuard() {
                std::lock_guard<std::mutex> lock(relay.mutex_);
                if (--relay.in_flight_ == 0) relay.drained_.notify_all();
            }
        } request{*this};
        rebuild();
    }

    void release() {
        std::unique_lock<std::mutex> lock(mutex_);
        released_ = true;
        rebuild_ = nullptr;
        drained_.wait(lock, [this] { return in_flight_ == 0; });
    }

  private:
    std::mutex mutex_;
    std::condition_variable drained_;
    std::function<void()> rebuild_;
    std::size_t in_flight_ = 0;
    bool released_ = false;
};

}  // namespace models
}  // namespace lemon
