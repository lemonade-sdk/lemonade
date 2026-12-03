#pragma once

#include <functional>
#include <mutex>

namespace lemon {
namespace models {

class RebuildRelay {
  public:
    void bind_once(std::function<void()> rebuild) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!rebuild_ && !released_) rebuild_ = std::move(rebuild);
    }

    void request() {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (rebuild_) rebuild_();
    }

    void release() {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        released_ = true;
        rebuild_ = nullptr;
    }

  private:
    std::recursive_mutex mutex_;
    std::function<void()> rebuild_;
    bool released_ = false;
};

}  // namespace models
}  // namespace lemon
