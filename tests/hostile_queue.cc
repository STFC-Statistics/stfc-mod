// The hostile queue selection's decisions: target matching, selection order and batch pacing.
// They do not model the game's ABI or frame timing.

#include "features/hostile_queue_logic.h"

#include <iostream>
#include <limits>
#include <stdexcept>

static int checks = 0;
void       Check(bool value, const char* message)
{
  ++checks;
  if (!value)
    throw std::runtime_error(message);
}

int main()
{
  try {
    using namespace hostile_queue;
    Target clicked{900000000000000001LL, 42, 1, 100, 40, 0, 0, 0, 0, true};
    auto   near = clicked;
    near.id += 1;
    near.x   = 1;
    auto far = clicked;
    far.id += 2;
    far.x       = 3;
    auto middle = clicked;
    middle.id += 3;
    middle.x = 2;
    std::vector<Target> many;
    for (int i = 1; i < 20; ++i) {
      auto target = clicked;
      target.id += i;
      target.x = i;
      many.push_back(target);
    }
    Check(Select(clicked, many, 9, 0).size() == 9, "selected ship nine-slot capacity");
    {
      PacedBatch nine;
      Check(nine.Start(20, clicked, Select(clicked, many, 9, 0), 9, 0, 1000), "nine-target input regression starts");
      for (int i = 0; i < 9; ++i) {
        const auto now = 1000 + (i + 1) * PacedBatch::IntervalMs;
        Check(nine.Tick(now) == BatchTick::kReady, "ordinary clicks allow each of nine paced additions");
        nine.Confirm(now);
      }
      Check(!nine.Active() && nine.cursor == 9, "nine-target batch finishes without a two-target stop");
    }
    Check(Select(clicked, many, 3, 0).size() == 3, "switching to lower-capacity ship respects its limit");
    PacedBatch batch;
    Check(batch.Start(20, clicked, {clicked.id, near.id, far.id}, 3, 0, 1000), "finite paced batch starts");
    Check(batch.Tick(1000) == BatchTick::kWaiting, "first addition waits instead of bursting after preview");
    Check(batch.Tick(1749) == BatchTick::kWaiting, "minimum gap enforced");
    Check(batch.Tick(1750) == BatchTick::kReady && batch.Next() == clicked.id, "clicked target first at due time");
    batch.Confirm(1750);
    Check(batch.Tick(2000) == BatchTick::kWaiting, "cannot add another target in same interval");
    Check(batch.Tick(2500) == BatchTick::kReady && batch.Next() == near.id, "second fixed target at next interval");
    batch.Confirm(2700);
    Check(batch.Tick(3449) == BatchTick::kWaiting, "late frames do not cause catch-up bursts");
    Check(batch.Tick(3450) == BatchTick::kReady, "late confirmation starts a fresh full interval");
    batch.Confirm(3450);
    Check(!batch.Active() && batch.Tick(5000) == BatchTick::kInactive, "completed batch never refills");
    Check(!batch.Start(20, clicked, {clicked.id, near.id}, 2, 1, 6000), "cannot exceed original remaining slots");
    Check(batch.Start(20, clicked, {clicked.id}, 2, 1, 6000), "new explicit gesture may start another batch");
    Check(!batch.Start(20, clicked, {near.id}, 3, 0, 6001), "overlapping batches refused");
    batch.Cancel();
    Check(!batch.Active() && batch.Next() == 0, "queue clear or rejection cancels remaining targets");
    batch.Start(20, clicked, {clicked.id}, 3, 0, 7000);
    Check(batch.Tick(9001) == BatchTick::kExpired && !batch.Active(), "long frame gap cancels instead of replaying");
    batch.Start(20, clicked, {clicked.id}, 3, 0, 10000);
    Check(batch.Tick(9999) == BatchTick::kExpired, "clock regression cancels");
    batch.Start(20, clicked, {clicked.id}, 3, 0, 11000);
    batch.Tick(12000);
    batch.Tick(13000);
    batch.Tick(14000);
    Check(batch.Tick(14950) == BatchTick::kExpired, "uncompleted batch has a finite deadline");
    Check(Select(clicked, {far, near, middle}, 3, 0) == std::vector<int64_t>{clicked.id, near.id, middle.id},
          "clicked first, nearest next, full-width IDs");
    Check(Select(clicked, {far, near, middle}, 3, 2) == std::vector<int64_t>{clicked.id}, "existing queue preserved");
    Check(Select(clicked, {near}, 1, 0).size() == 1, "single slot");
    Check(Select(clicked, {near}, 3, 3).empty(), "full queue");
    Check(Select(clicked, {near}, 0, 0).empty(), "locked capacity");
    Check(Select(clicked, {near}, 3, -1).empty(), "unreadable count");
    Check(Select(clicked, {clicked, near, near}, 5, 0).size() == 2, "deduplicate");
    auto other = near;
    other.level++;
    Check(Select(clicked, {other}, 5, 0).size() == 1, "level mismatch");
    other = near;
    other.hull++;
    Check(Select(clicked, {other}, 5, 0).size() == 1, "hull mismatch");
    other = near;
    other.system++;
    Check(Select(clicked, {other}, 5, 0).size() == 1, "system mismatch");
    other = near;
    other.galaxy++;
    Check(Select(clicked, {other}, 5, 0).size() == 1, "galaxy mismatch");
    other = near;
    other.instance++;
    Check(Select(clicked, {other}, 5, 0).size() == 1, "instance mismatch");
    other          = near;
    other.eligible = false;
    Check(Select(clicked, {other}, 5, 0).size() == 1, "ineligible candidate");
    other   = near;
    other.x = std::numeric_limits<double>::quiet_NaN();
    Check(Select(clicked, {other}, 5, 0).size() == 1, "invalid coordinates");
    other    = near;
    other.id = 0;
    Check(Select(clicked, {other}, 5, 0).size() == 1, "missing ID");
    other   = near;
    other.x = -1;
    Check(Select(clicked, {other, near}, 5, 0)[1] == near.id, "stable distance ties");
    // Loosened matching: level modes and hull constraints lift independently, system constraints never do.
    auto lower = near;
    lower.level--;
    auto higher = near;
    higher.level += 2;
    Check(Select(clicked, {lower}, 5, 0).size() == 1, "strict level mismatch");
    Check(Select(clicked, {lower}, 5, 0, true, LevelMatch::kAny).size() == 2, "any level matches");
    Check(Select(clicked, {lower}, 5, 0, true, LevelMatch::kAny)[1] == lower.id, "any level picks the mismatch");
    Check(Select(clicked, {lower}, 5, 0, true, LevelMatch::kUpTo).size() == 2, "up-to matches lower levels");
    Check(Select(clicked, {higher}, 5, 0, true, LevelMatch::kUpTo).size() == 1, "up-to refuses higher levels");
    Check(Select(clicked, {higher}, 5, 0, true, LevelMatch::kAny).size() == 2, "any matches higher levels");
    Check(Select(clicked, {higher}, 5, 0, true, LevelMatch::kExact).size() == 1, "exact refuses higher levels");
    auto alien = near;
    alien.hull += 7;
    Check(Select(clicked, {alien}, 5, 0, false, LevelMatch::kExact).size() == 2, "loose hull matches");
    Check(Select(clicked, {alien}, 5, 0).size() == 1, "strict hull mismatch");
    alien.system++;
    Check(Select(clicked, {alien}, 5, 0, false, LevelMatch::kAny).size() == 1, "system never loosens");
    // Seeded pacing: intervals vary within 550-950 ms; unseeded stays exact for determinism.
    {
      PacedBatch jittered;
      jittered.jitter_state = 12345u;
      Check(jittered.Start(20, clicked, {clicked.id, near.id, far.id}, 3, 0, 1000), "jittered batch starts");
      int64_t now       = 1000;
      bool    varied    = false;
      int64_t lastReady = 0;
      for (int added = 0; added < 3; ++added) {
        // Find the next ready time within the jittered window.
        int64_t readyAt = 0;
        for (int64_t probe = now; probe <= now + 2000; ++probe) {
          if (jittered.Tick(probe) == BatchTick::kReady) {
            readyAt = probe;
            break;
          }
        }
        Check(readyAt > 0, "jittered addition becomes ready");
        if (readyAt == 0)
          break;
        const auto gap = readyAt - now;
        Check(gap >= 540 && gap <= 960, "jittered gap inside the randomized window");
        if (lastReady && gap != lastReady)
          varied = true;
        lastReady = gap;
        jittered.Confirm(readyAt);
        now = readyAt;
      }
      Check(varied, "seeded jitter varies the intervals");
      Check(PacedBatch{}.Interval() == PacedBatch::IntervalMs, "unseeded pacing stays exact");
    }
    clicked.eligible = false;
    Check(Select(clicked, {near}, 5, 0).empty(), "invalid click cannot select neighbors");
    std::cout << "Hostile queue selection tests passed (" << checks << " checks)\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
