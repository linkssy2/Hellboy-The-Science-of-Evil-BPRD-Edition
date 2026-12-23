#pragma once
#include <functional>
#include <utility>

namespace rex {
class ScopeGuard {
 public:
  ScopeGuard() = default;
  explicit ScopeGuard(std::function<void()> cleanup) : cleanup_(std::move(cleanup)) {}
  ScopeGuard(const ScopeGuard&) = delete;
  ScopeGuard& operator=(const ScopeGuard&) = delete;
  ScopeGuard(ScopeGuard&& other) noexcept : cleanup_(std::exchange(other.cleanup_, {})) {}
  ScopeGuard& operator=(ScopeGuard&& other) noexcept {
    if (this != &other) { Reset(); cleanup_ = std::exchange(other.cleanup_, {}); }
    return *this;
  }
  ~ScopeGuard() { Reset(); }
  void Reset() { if (auto cleanup = std::exchange(cleanup_, {})) cleanup(); }
 private:
  std::function<void()> cleanup_;
};
}
