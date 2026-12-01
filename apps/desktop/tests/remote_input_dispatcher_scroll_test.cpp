#include "remote_input_dispatcher.h"

#include <condition_variable>
#include <iostream>
#include <mutex>
#include <vector>

namespace {

crossdesk::RemoteAction Scroll(float x, float y, bool precise = true,
                               crossdesk::ScrollPhase phase = crossdesk::ScrollPhase::none,
                               crossdesk::MomentumPhase momentum = crossdesk::MomentumPhase::none) {
  crossdesk::RemoteAction action{};
  action.type = crossdesk::ControlType::mouse;
  action.m.flag = crossdesk::MouseFlag::wheel_vertical;
  action.m.s = precise ? 0 : 1;
  action.m.precise_scroll = precise;
  action.m.scroll_x = x;
  action.m.scroll_y = y;
  action.m.scroll_phase = phase;
  action.m.momentum_phase = momentum;
  return action;
}

bool Expect(bool condition, const char* message) {
  if (!condition) std::cerr << message << '\n';
  return condition;
}

}  // namespace

int main() {
  using crossdesk::RemoteInputDispatcher;
  std::mutex mutex;
  std::condition_variable changed;
  bool first_started = false;
  bool release_first = false;
  std::vector<std::pair<std::string, crossdesk::RemoteAction>> applied;

  RemoteInputDispatcher dispatcher(
      [&](const std::string& id, const crossdesk::RemoteAction& action) {
        std::unique_lock lock(mutex);
        applied.emplace_back(id, action);
        if (!first_started) {
          // Hold the injector so later packets form a backlog.
          first_started = true;
          changed.notify_all();
          changed.wait(lock, [&] { return release_first; });
        }
        return crossdesk::InputOutcome::applied;
      },
      [](const std::string&) { return crossdesk::InputOutcome::applied; });
  dispatcher.Connect("a");
  dispatcher.Connect("b");
  dispatcher.Connect("c");

  using Result = RemoteInputDispatcher::Result;
  bool ok = Expect(dispatcher.Push("a", Scroll(0, 1)) == Result::queued,
                   "first scroll should queue");
  {
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] { return first_started; });
  }
  ok &= Expect(dispatcher.Push("a", Scroll(0.25f, 2)) == Result::queued,
               "backlog head should queue");
  ok &= Expect(dispatcher.Push("a", Scroll(0.5f, 3)) == Result::coalesced,
               "consecutive precise scroll should merge");
  ok &= Expect(dispatcher.Push("a", Scroll(0, 4)) == Result::coalesced,
               "an idle axis should merge with either direction");
  ok &= Expect(dispatcher.Push("a", Scroll(0, -4)) == Result::queued,
               "a reversal must not cancel queued motion");
  ok &= Expect(dispatcher.Push("a", Scroll(0, -9000)) == Result::coalesced,
               "a backlog within the packet limit should merge");
  ok &= Expect(dispatcher.Push("a", Scroll(0, -2000)) == Result::queued,
               "a sum beyond the packet limit must not lose distance");
  using P = crossdesk::ScrollPhase;
  using M = crossdesk::MomentumPhase;
  ok &= Expect(dispatcher.Push("c", Scroll(0, 1, true, P::changed)) == Result::queued,
               "first staged scroll should queue");
  ok &= Expect(dispatcher.Push("c", Scroll(0, 1, true, P::changed)) == Result::coalesced,
               "same-stage motion should merge");
  ok &= Expect(dispatcher.Push("c", Scroll(0, 0, true, P::ended)) == Result::queued,
               "a gesture end must not merge into motion");
  ok &= Expect(dispatcher.Push("c", Scroll(0, 2, true, P::none, M::changed)) == Result::queued,
               "momentum must not merge into another stage");
  ok &= Expect(dispatcher.Push("c", Scroll(0, 2, true, P::none, M::changed)) == Result::coalesced,
               "momentum should merge with momentum");
  ok &= Expect(dispatcher.Push("b", Scroll(0, 5)) == Result::queued,
               "another controller must not merge");
  ok &= Expect(dispatcher.Push("b", Scroll(0, 0, false)) == Result::queued,
               "a stepped wheel must not merge");
  ok &= Expect(dispatcher.Push("b", Scroll(0, 6)) == Result::queued,
               "a precise scroll after a stepped wheel must not merge");
  {
    std::lock_guard lock(mutex);
    release_first = true;
  }
  changed.notify_all();
  dispatcher.WaitIdle();

  std::lock_guard lock(mutex);
  ok &= Expect(applied.size() == 10, "unexpected injected packet count");
  if (applied.size() == 10) {
    ok &= Expect(applied[4].first == "c" && applied[4].second.m.scroll_y == 2 &&
                     applied[5].second.m.scroll_phase == P::ended &&
                     applied[6].second.m.momentum_phase == M::changed &&
                     applied[6].second.m.scroll_y == 4,
                 "staged scrolls merged across a boundary");
    applied.erase(applied.begin() + 4, applied.begin() + 7);
  }
  if (applied.size() == 7) {
    const auto& merged = applied[1].second.m;
    ok &= Expect(applied[1].first == "a" && merged.precise_scroll &&
                     merged.scroll_x == 0.75f && merged.scroll_y == 9,
                 "merged scroll should carry the summed distance");
    ok &= Expect(applied[2].first == "a" && applied[2].second.m.scroll_y == -9004,
                 "reversed backlog should merge only in its own direction");
    ok &= Expect(applied[3].first == "a" && applied[3].second.m.scroll_y == -2000,
                 "over-limit scroll should stay separate");
    ok &= Expect(applied[4].first == "b" && applied[4].second.m.scroll_y == 5,
                 "other controller scroll changed");
    ok &= Expect(!applied[5].second.m.precise_scroll &&
                     applied[5].second.m.s == 1,
                 "stepped wheel changed");
    ok &= Expect(applied[6].second.m.scroll_y == 6,
                 "scroll after stepped wheel changed");
  }
  dispatcher.Stop();
  if (!ok) return 1;
  std::cout << "remote input dispatcher scroll: PASS\n";
  return 0;
}
