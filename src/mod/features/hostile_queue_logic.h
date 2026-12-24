#pragma once

// The hostile queue selection's game-free decisions: which snapshot targets are eligible, which of them a click
// selects, and how one finite batch of native queue additions is paced. The feature file feeds these from live
// game objects; the tests feed them literals.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <utility>
#include <vector>

namespace hostile_queue
{
struct Target {
  int64_t id = 0, hull = 0, galaxy = 0, system = 0;
  int     level = 0, instance = 0;
  double  x = 0, y = 0, z = 0;
  bool    eligible = false;
};

inline bool Eligible(const Target& target)
{
  return target.eligible && target.id > 0 && target.hull > 0 && target.level > 0 && target.system > 0
         && std::isfinite(target.x) && std::isfinite(target.y) && std::isfinite(target.z);
}

// How candidate levels compare to the clicked target's: exact only, up to it, or any.
enum class LevelMatch { kExact, kUpTo, kAny };

inline bool LevelMatches(int level, int clicked_level, LevelMatch mode)
{
  switch (mode) {
  case LevelMatch::kExact:
    return level == clicked_level;
  case LevelMatch::kUpTo:
    return level <= clicked_level;
  case LevelMatch::kAny:
    return true;
  }
  return false;
}

// The clicked target first, then the matching candidates nearest it, capped at what the queue can still hold.
// Matching is same hull, same level, same system and instance; the batch never searches for replacements later.
inline std::vector<int64_t> Select(const Target& clicked, const std::vector<Target>& candidates, int capacity,
                                   int count, bool match_hull = true, LevelMatch level_match = LevelMatch::kExact)
{
  if (!Eligible(clicked) || capacity <= 0 || count < 0 || count >= capacity)
    return {};
  std::vector<Target>         matching;
  std::unordered_set<int64_t> seen{clicked.id};
  for (const auto& target : candidates) {
    if (Eligible(target) && (!match_hull || target.hull == clicked.hull)
        && LevelMatches(target.level, clicked.level, level_match) && target.galaxy == clicked.galaxy
        && target.system == clicked.system && target.instance == clicked.instance && seen.insert(target.id).second)
      matching.push_back(target);
  }
  const auto distance = [&clicked](const Target& target) {
    return std::hypot(target.x - clicked.x, target.y - clicked.y, target.z - clicked.z);
  };
  std::sort(matching.begin(), matching.end(), [&](const auto& a, const auto& b) {
    const auto da = distance(a), db = distance(b);
    return da == db ? a.id < b.id : da < db;
  });
  std::vector<int64_t> result{clicked.id};
  for (const auto& target : matching) {
    if (result.size() >= static_cast<size_t>(capacity - count))
      break;
    result.push_back(target.id);
  }
  return result;
}

enum class BatchTick { kInactive, kWaiting, kReady, kExpired };

// One finite batch of target ids, added to the native queue one at a time. No refill, no replacement search:
// when anything stops validating, the batch is over and the native queue keeps whatever was already added.
struct PacedBatch {
  static constexpr int64_t IntervalMs = 750;
  int64_t                  player = 0, nextAt = 0, lastTick = 0, expires = 0;
  Target                   seed;
  int                      capacity = 0, existing = 0;
  size_t                   cursor = 0;
  std::vector<int64_t>     ids;

  // A zero state draws no jitter, which keeps the pacing exact for tests. Seeded, every interval is
  // IntervalMs - 200 plus a uniform 0..400, so additions keep human-paced irregular timing.
  uint32_t jitter_state = 0;

  uint32_t Jitter()
  {
    if (!jitter_state)
      return 0;
    jitter_state ^= jitter_state << 13;
    jitter_state ^= jitter_state >> 17;
    jitter_state ^= jitter_state << 5;
    return jitter_state % 401;
  }
  int64_t Interval()
  { return jitter_state ? IntervalMs - 200 + static_cast<int64_t>(Jitter()) : IntervalMs; }

  bool Active() const
  { return player > 0 && cursor < ids.size(); }
  void Cancel()
  {
    player = 0;
    ids.clear();
    cursor = 0;
  }
  bool Start(int64_t playerId, const Target& target, std::vector<int64_t> targets, int limit, int count, int64_t now)
  {
    if (Active() || playerId <= 0 || limit <= 0 || count < 0 || count >= limit || targets.empty()
        || targets.size() > static_cast<size_t>(limit - count))
      return false;
    player   = playerId;
    seed     = target;
    ids      = std::move(targets);
    capacity = limit;
    existing = count;
    cursor   = 0;
    nextAt   = now + Interval();
    lastTick = now;
    expires  = now + (IntervalMs + 200) * ids.size() + 3000;
    return true;
  }
  BatchTick Tick(int64_t now)
  {
    if (!Active())
      return BatchTick::kInactive;
    if (now < lastTick || now - lastTick > 2000 || now >= expires) {
      Cancel();
      return BatchTick::kExpired;
    }
    lastTick = now;
    return now >= nextAt ? BatchTick::kReady : BatchTick::kWaiting;
  }
  int64_t Next() const
  { return Active() ? ids[cursor] : 0; }
  void Confirm(int64_t now)
  {
    if (!Active())
      return;
    ++cursor;
    nextAt = now + Interval();
  }
};
} // namespace hostile_queue
