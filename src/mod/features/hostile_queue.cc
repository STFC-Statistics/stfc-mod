// [control].hostile_queue_t_click and [shortcuts].queue_hostiles: one finite, paced native action queue on a
// target card.
//
// Pressing the shortcut in system view with a hostile's card open queues it and the matching hostiles nearest it -
// same system and instance, with hull and level matching set in the in-game Mod Settings - on the selected
// ship's native action queue, one addition per randomized 550-950 ms interval, up to what the queue can still
// hold. The batch is finite: it never refills and never searches for replacements.
//
// The gesture is a key press only, never a click: the primary action is bound to the mouse, so a chorded
// click would attack the target directly, and a direct engagement clears the queue natively. The key press
// goes through the shortcut registry, so its chord is one the player can rebind. The target is
// the one the open card shows, resolved the way the queue button resolves it. Capacity, count and validity
// come straight from the ActionQueueManager - the combat preview's count context is a UI facade over those
// same calls - so neither the preview lifecycle nor the screen the player is looking at takes part in the
// batch. Escape in system view, losing the selection, the ship leaving the system or a target going invalid
// ends the batch; whatever was already added stays queued.

#include "config.h"
#include "features/features.h"
#include "features/hostile_queue_logic.h"
#include "shortcuts.h"

#include "game/app.h"
#include "game/fleet.h"
#include "game/navigation.h"
#include "game/queues.h"
#include "game/viewers.h"

#include <il2cpp/hook.h>
#include <spdlog/spdlog.h>
#include <unity/input.h>
#include <unity/tracker.h>

#include <chrono>
#include <vector>

namespace
{
hostile_queue::PacedBatch hostile_batch;

int64_t HostileMilliseconds()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void CancelHostileBatch(const char* reason)
{
  if (hostile_batch.Active())
    spdlog::info("[HostileQueueSelection] Cancelled after {}/{} additions: {}", hostile_batch.cursor,
                 hostile_batch.ids.size(), reason);
  hostile_batch.Cancel();
}

void ResetHostileQueueSelection()
{
  hostile_batch.Cancel();
}

bool HostileSameAddress(NodeAddress* address, const hostile_queue::Target& seed)
{
  return address && address->Galaxy() == seed.galaxy && address->System() == seed.system
         && address->Instance() == seed.instance;
}

// A target worth queueing: a living hostile ship of a standard hull that nothing keeps out of action queues.
// The native IsTargetValid is private and deliberately not bound; the public GetActionQueueState covers the
// fleet-side rules, and these properties cover the target-side ones.
hostile_queue::Target HostileSnapshot(FleetDeployedData* fleet)
{
  hostile_queue::Target target;
  if (!fleet || fleet->FleetType() != DeployedFleetType::Marauder)
    return target;
  auto* hull = fleet->Hull();
  // Hidden hostiles are cloaked and not detected: the Cloaked status effect hides them and the Detected one
  // reveals them again. Fleets that are simply visible carry neither, so the Detected effect never gates on
  // its own - only the combination does, which is how the game itself treats engagement of cloaked targets.
  const bool hidden = fleet->HasActiveStatusEffect(StatusEffectType::Cloaked) && !fleet->IsDetected();
  if (!hull || fleet->IsDestroyed() || fleet->CurrentlyBattling() || fleet->IsInActionQueue()
      || fleet->BlockFromQueue() || hidden)
    return target;
  const auto type = hull->Type();
  if (type != HullType::Destroyer && type != HullType::Survey && type != HullType::Explorer
      && type != HullType::Battleship)
    return target;
  auto* address = fleet->address();
  if (!address)
    return target;
  const auto position = fleet->SystemPosition();
  target.id           = fleet->Id();
  target.hull         = fleet->HullId();
  target.level        = fleet->Level();
  target.galaxy       = address->Galaxy();
  target.system       = address->System();
  target.instance     = address->Instance();
  target.x            = position.x;
  target.y            = position.y;
  target.z            = position.z;
  target.eligible     = true;
  return target;
}

FleetPlayerData* HostileSelectedShip()
{
  auto* manager = FleetsManager::Existing();
  return manager ? manager->GetSelectedFleetData() : nullptr;
}

// Builds the batch from one click: validate the selected ship's queue state, snapshot the system once, pick
// the matching hostiles. Everything here reads through the game's public manager surface.
void StartHostileBatch(int64_t target_id)
{
  auto* player     = HostileSelectedShip();
  auto* queue      = ActionQueueManager::Existing();
  auto* deployment = DeploymentManager::Existing();
  if (!player || player->Id() <= 0 || !queue || !deployment)
    return;
  // Validated with the methods the native queue button itself uses. The manager's GetActionQueueState looks
  // convenient, but nothing in the client calls it and its rules have drifted from the queue's real ones.
  if (!queue->IsQueueUnlocked()) {
    spdlog::info("[HostileQueueSelection] Cannot queue on ship {}: action queue locked or disabled", player->Id());
    return;
  }
  if (queue->IsQueueFull(player)) {
    spdlog::info("[HostileQueueSelection] Cannot queue on ship {}: queue full", player->Id());
    return;
  }
  const auto capacity = queue->GetMaxQueueable();
  const auto count    = queue->GetActionQueueCount(player);
  if (capacity <= 0 || count < 0 || count >= capacity)
    return;
  const auto clicked = HostileSnapshot(deployment->GetDeployedFleet(target_id));
  auto*      own     = deployment->GetDeployedFleet(player->Id());
  if (!hostile_queue::Eligible(clicked)) {
    spdlog::info("[HostileQueueSelection] Target not queueable: hidden, destroyed, battling or already queued");
    return;
  }
  if (!own || !HostileSameAddress(own->address(), clicked))
    return;

  // Scope 1 is NonLocalPlayer. Snapshot once; never search for replacements or refill.
  auto* enumerable = deployment->GetDeployedFleets(1);
  auto* enumerator = enumerable ? enumerable->GetEnumerator() : nullptr;
  if (!enumerator)
    return;
  struct HostileEnumeratorScope {
    il2cpp::Enumerator* value;
    ~HostileEnumeratorScope()
    {
      if (auto* disposable = value->As<il2cpp::Disposable>())
        disposable->Dispose();
    }
  } scope{enumerator};
  const auto                         started = HostileMilliseconds();
  std::vector<hostile_queue::Target> candidates;
  while (enumerator->MoveNext()) {
    if (HostileMilliseconds() - started > 100) {
      spdlog::warn("[HostileQueueSelection] Snapshot exceeded 100 ms; no targets added");
      return;
    }
    auto* object = enumerator->Current();
    candidates.push_back(HostileSnapshot(object ? object->As<FleetDeployedData>() : nullptr));
  }
  const auto& control = Config::Get().control;
  auto        ids     = hostile_queue::Select(clicked, candidates, capacity, count, control.hostile_queue_match_hull,
                                              control.hostile_queue_match_level);
  if (ids.empty())
    spdlog::info("[HostileQueueSelection] No matching hostiles in this system; nothing to queue");
  // A nonzero seed randomizes every interval: human-paced irregular additions instead of a metronome.
  hostile_batch.jitter_state = static_cast<uint32_t>(HostileMilliseconds()) * 2654435761u | 1u;
  if (hostile_batch.Start(player->Id(), clicked, std::move(ids), capacity, count, HostileMilliseconds()))
    spdlog::info("[HostileQueueSelection] Scheduled {} targets for ship {} (queue {}/{})", hostile_batch.ids.size(),
                 player->Id(), count, capacity);
}

void ProcessHostileBatch()
{
  const auto tick = hostile_batch.Tick(HostileMilliseconds());
  if (tick == hostile_queue::BatchTick::kExpired) {
    spdlog::info("[HostileQueueSelection] Stale batch cancelled; no replay");
    return;
  }
  if (tick == hostile_queue::BatchTick::kInactive)
    return;
  auto* player = HostileSelectedShip();
  if (!player || player->Id() != hostile_batch.player) {
    CancelHostileBatch("selected ship changed");
    return;
  }
  if (tick == hostile_queue::BatchTick::kWaiting)
    return;
  auto* queue      = ActionQueueManager::Existing();
  auto* deployment = DeploymentManager::Existing();
  if (!queue || !deployment || !queue->IsQueueUnlocked() || queue->IsQueueFull(player)) {
    CancelHostileBatch("native queue unavailable or full");
    return;
  }
  const auto seed = hostile_batch.seed;
  auto*      own  = deployment->GetDeployedFleet(player->Id());
  if (!own || !HostileSameAddress(own->address(), seed)) {
    CancelHostileBatch("ship left original system/instance");
    return;
  }
  const auto id   = hostile_batch.Next();
  const auto live = HostileSnapshot(deployment->GetDeployedFleet(id));
  // The same matching the selection used, since a loosened batch legitimately holds other hulls and levels.
  const auto& control  = Config::Get().control;
  const bool  matching = (!control.hostile_queue_match_hull || live.hull == seed.hull)
                        && hostile_queue::LevelMatches(live.level, seed.level, control.hostile_queue_match_level);
  if (!hostile_queue::Eligible(live) || !matching || live.galaxy != seed.galaxy || live.system != seed.system
      || live.instance != seed.instance) {
    CancelHostileBatch("next target no longer valid; no replacement search");
    return;
  }
  const auto before = queue->GetActionQueueCount(player);
  if (before < 0 || before >= hostile_batch.capacity) {
    CancelHostileBatch("original capacity reached");
    return;
  }
  queue->AddActionToQueue(id);
  // ClearQueue can run reentrantly during the native call.
  if (!hostile_batch.Active() || hostile_batch.Next() != id)
    return;
  if (queue->GetActionQueueCount(player) != before + 1) {
    CancelHostileBatch("native addition not locally confirmed; no retry");
    return;
  }
  hostile_batch.Confirm(HostileMilliseconds());
  spdlog::debug("[HostileQueueSelection] Added {}/{} target={}", hostile_batch.cursor, hostile_batch.ids.size(), id);
  if (!hostile_batch.Active())
    spdlog::info("[HostileQueueSelection] Finite batch complete; no refill");
}

void ActionQueueManager_ClearQueue_HostileHook(auto original, ActionQueueManager* _this, FleetPlayerData* player)
{
  // The game clears queues from its own housekeeping - fleet state events, engagement handoffs - not only when
  // the player asks it to. A clear that empties nothing is always housekeeping: nothing the batch added is
  // gone, so the batch survives it. A clear with items in it ends the batch, deliberate or not, since the two
  // cannot be told apart here.
  const auto count = player && hostile_batch.Active() && _this ? _this->GetActionQueueCount(player) : 0;
  if (count > 0)
    CancelHostileBatch("native queue cleared");
  else if (hostile_batch.Active())
    spdlog::debug("[HostileQueueSelection] Ignoring housekeeping clear of an empty queue");
  original(_this, player);
}

// The hostile the open pre-scan card shows, resolved like the queue button resolves it. Fleet POIs are
// interactable type 5 in the client's catalog.
void TriggerHostileBatch()
{
  for (auto* viewer : unity::Instances<PreScanTargetWidget>()) {
    if (!viewer->isActiveAndEnabled())
      continue;
    auto* context = viewer->Context();
    auto* poi     = context ? context->Poi() : nullptr;
    if (!poi || poi->InteractableType() != 5)
      continue;
    const auto id = poi->ID();
    if (id <= 0)
      continue;
    // An in-flight batch belongs to an earlier request; only a completed new gesture replaces it.
    CancelHostileBatch("new queue hostiles request");
    StartHostileBatch(id);
    return;
  }
  spdlog::info("[HostileQueueSelection] No hostile target card open; nothing to queue");
}

void HostileQueueFrame()
{
  if (!Config::Get().control.hostile_queue_t_click) {
    CancelHostileBatch("feature disabled");
    return;
  }
  const bool in_system = Hub::CurrentSection() == SectionID::Navigation_System;
  // Escape is the stop gesture, but only in system view, where the feature acts; everywhere else the batch
  // finishes on its own, since nothing about the additions depends on the screen the player is looking at.
  if (in_system && unity::Key::Pressed(unity::KeyCode::Escape)) {
    CancelHostileBatch("Escape");
    return;
  }
  ProcessHostileBatch();
  if (in_system && !unity::Key::IsInputFocused() && Shortcut::IsDown(Action::kQueueHostiles))
    TriggerHostileBatch();
}

bool InstallHostileQueueSelection()
{
  // Missing negative predicates would otherwise read as false and permit an unsafe native addition.
  using Fleet = FleetDeployedData::Class;
  // A missing HasActiveStatusEffect reads cloaked as false, which would permit queueing hidden hostiles.
  if (!Fleet::HasProperty<"IsDestroyed", bool>() || !Fleet::HasProperty<"CurrentlyBattling", bool>()
      || !Fleet::HasProperty<"IsInActionQueue", bool>() || !Fleet::HasProperty<"BlockFromQueue", bool>()
      || !Fleet::Method<bool(StatusEffectType)>("HasActiveStatusEffect")) {
    spdlog::warn("[HostileQueueSelection] Required target exclusion predicates unavailable; disabled");
    return false;
  }
  il2cpp::HookSet hooks("HostileQueueSelection");
  IL2CPP_STAGE(hooks, ActionQueueManager::Class::Method<void(FleetPlayerData*)>("ClearQueue"),
               ActionQueueManager_ClearQueue_HostileHook);
  return hooks.Commit();
}
} // namespace

const Feature kHostileQueueSelection{"HostileQueueSelection", &Config::Patches::hostilequeueselectionhooks,
                                     InstallHostileQueueSelection, HostileQueueFrame, ResetHostileQueueSelection};
