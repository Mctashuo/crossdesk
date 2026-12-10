#include "remote_input_dispatcher.h"
#include "scroll_pacer.h"

#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>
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

bool CheckPacer() {
  using namespace std::chrono;
  using Pacer = crossdesk::ScrollPacer;
  const auto t0 = Pacer::Clock::now();
  bool ok = true;
  Pacer pacer;
  // A burst of packets created 16 ms apart replays at that spacing.
  ok &= Expect(pacer.Schedule(t0, 1'000'000, true) == t0 + Pacer::kDelay, "first packet");
  ok &= Expect(pacer.Schedule(t0 + 30ms, 1'016'000, false) == t0 + Pacer::kDelay + 16ms,
               "on-time packet keeps its spacing");
  ok &= Expect(pacer.Schedule(t0 + 30ms, 1'032'000, false) == t0 + Pacer::kDelay + 32ms,
               "burst packet keeps its spacing");
  // A packet later than the buffer plays at once, and the next follows it.
  ok &= Expect(pacer.Schedule(t0 + 200ms, 1'048'000, false) == t0 + 200ms, "late packet");
  ok &= Expect(pacer.Schedule(t0 + 200ms, 1'064'000, false) == t0 + 216ms,
               "packet after a late one keeps its spacing");
  // Delay beyond the limit is trimmed back to the buffer.
  ok &= Expect(pacer.Schedule(t0 + 201ms, 1'200'000, false) == t0 + 201ms + Pacer::kDelay,
               "excess delay is trimmed");
  // A pause, a new gesture or a clock step starts a new timeline.
  ok &= Expect(pacer.Schedule(t0 + 300ms, 2'000'000, false) == t0 + 300ms + Pacer::kDelay,
               "pause re-anchors");
  ok &= Expect(pacer.Schedule(t0 + 301ms, 2'016'000, true) == t0 + 301ms + Pacer::kDelay,
               "gesture start re-anchors");
  ok &= Expect(pacer.Schedule(t0 + 302ms, 1'000'000, false) == t0 + 302ms + Pacer::kDelay,
               "clock step re-anchors");
  return ok;
}

bool CheckPacedDispatch() {
  using namespace std::chrono;
  using Clock = steady_clock;
  std::mutex mutex;
  std::vector<std::pair<Clock::time_point, crossdesk::RemoteAction>> applied;
  crossdesk::RemoteInputDispatcher dispatcher(
      [&](const std::string&, const crossdesk::RemoteAction& action) {
        std::lock_guard lock(mutex);
        applied.emplace_back(Clock::now(), action);
        return crossdesk::InputOutcome::applied;
      },
      [](const std::string&) { return crossdesk::InputOutcome::applied; });
  dispatcher.Connect("a");
  // Packets created 16 ms apart: the first arrives on time, the next three
  // late and together, as after a network stall.
  Clock::time_point pushed[4];
  for (int i = 0; i < 4; ++i) {
    if (i == 1) std::this_thread::sleep_until(pushed[0] + 48ms);
    pushed[i] = Clock::now();
    auto scroll = Scroll(0, 1, true,
                         i ? crossdesk::ScrollPhase::changed : crossdesk::ScrollPhase::began);
    scroll.m.scroll_time_us = 5'000'000 + i * 16'000;
    dispatcher.Push("a", scroll);
  }
  crossdesk::RemoteAction click{};
  click.type = crossdesk::ControlType::mouse;
  click.m.flag = crossdesk::MouseFlag::left_down;
  dispatcher.Push("a", click);
  dispatcher.WaitIdle();
  dispatcher.Stop();

  std::lock_guard lock(mutex);
  bool ok = Expect(applied.size() == 5, "paced burst should not merge");
  if (applied.size() != 5) return false;
  ok &= Expect(applied[4].second.m.flag == crossdesk::MouseFlag::left_down,
               "a click must not overtake paced scroll");
  // On time after the buffer; the late burst replays 16 ms apart from the
  // first late packet instead of all at once.
  const Clock::time_point expected[] = {pushed[0] + crossdesk::ScrollPacer::kDelay,
                                        pushed[1], pushed[1] + 16ms, pushed[1] + 32ms};
  for (int i = 0; i < 4; ++i) {
    const auto late = duration_cast<microseconds>(applied[i].first - expected[i]);
    // Never early; within a few ms of schedule on a precise timer.
    if (late < 0us || late >= 4ms) {
      std::cerr << "packet " << i << " late by " << late.count() << " us\n";
      ok = false;
    }
  }
  return ok;
}

int main() {
  if (!CheckPacer() || !CheckPacedDispatch()) return 1;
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
  auto detached = Scroll(0, 7);
  detached.mouse_display = 1;
  ok &= Expect(dispatcher.Push("b", detached) == Result::queued,
               "precise scroll on another display must not merge");
  detached.m.x = 0.75f;
  ok &= Expect(dispatcher.Push("b", detached) == Result::coalesced,
               "motion on the same detached display can merge");
  {
    std::lock_guard lock(mutex);
    release_first = true;
  }
  changed.notify_all();
  dispatcher.WaitIdle();

  std::lock_guard lock(mutex);
  ok &= Expect(applied.size() == 11, "unexpected injected packet count");
  if (applied.size() == 11) {
    ok &= Expect(applied[4].first == "c" && applied[4].second.m.scroll_y == 2 &&
                     applied[5].second.m.scroll_phase == P::ended &&
                     applied[6].second.m.momentum_phase == M::changed &&
                     applied[6].second.m.scroll_y == 4,
                 "staged scrolls merged across a boundary");
    ok &= Expect(applied.back().second.mouse_display == 1 &&
                     applied.back().second.m.x == 0.75f && applied.back().second.m.scroll_y == 14,
                 "merged motion must retain its display and latest hotspot");
    applied.pop_back();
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
