#include "speaker_capture_controller.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <utility>

using namespace crossdesk;
using namespace std::chrono_literals;

namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kResetAfter = 30ms;

struct Attempts {
  std::mutex mutex;
  std::condition_variable changed;
  unsigned destroyed = 0;

  bool WaitFor(unsigned count, std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, timeout, [&] { return destroyed >= count; });
  }
};

enum class Behavior { fail_start, stable_then_stop, stop_immediately };

class FakeCapturer final : public SpeakerCapturer {
 public:
  FakeCapturer(std::shared_ptr<Attempts> attempts, Behavior behavior)
      : attempts_(std::move(attempts)), behavior_(behavior) {}

  int Init(speaker_data_cb) override { return 0; }
  int Start() override { return behavior_ == Behavior::fail_start ? -1 : 0; }
  int Stop() override { return 0; }
  int Destroy() override {
    std::lock_guard lock(attempts_->mutex);
    ++attempts_->destroyed;
    attempts_->changed.notify_one();
    return 0;
  }
  bool IsRunning() const override {
    if (behavior_ != Behavior::stable_then_stop || confirmed_healthy_) return false;
    // Start timing at the first poll. Report at least one successful poll
    // past the reset threshold before simulating the loss.
    const auto now = Clock::now();
    if (first_poll_ == Clock::time_point{}) first_poll_ = now;
    confirmed_healthy_ = now - first_poll_ >= kResetAfter;
    return true;
  }

 private:
  std::shared_ptr<Attempts> attempts_;
  Behavior behavior_;
  mutable Clock::time_point first_poll_{};
  mutable bool confirmed_healthy_ = false;
};

void CheckRetryBudget(bool include_stable_run) {
  auto attempts = std::make_shared<Attempts>();
  SpeakerCaptureController::RetryPolicy policy{3, 3ms, 2ms, kResetAfter};
  SpeakerCaptureController controller(
      [attempts, include_stable_run, count = 0u]() mutable {
        ++count;
        auto behavior = Behavior::stop_immediately;
        if (include_stable_run && count == 1) behavior = Behavior::fail_start;
        if (include_stable_run && count == 2) behavior = Behavior::stable_then_stop;
        return std::make_unique<FakeCapturer>(attempts, behavior);
      },
      {}, policy);
  controller.SetEnabled(true);
  const unsigned expected = (include_stable_run ? 2 : 0) + policy.max_attempts;
  if (!attempts->WaitFor(expected, 2s) || attempts->WaitFor(expected + 1, 150ms) ||
      controller.IsRunning()) {
    std::cerr << "Incorrect retry budget after "
              << (include_stable_run ? "stable capture" : "repeated immediate failures") << '\n';
    std::exit(1);
  }
}
}  // namespace

int main() {
  CheckRetryBudget(false);
  CheckRetryBudget(true);
  std::cout << "Speaker capture retry budgets PASS\n";
}
