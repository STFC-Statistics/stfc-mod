// [control].hostile_queue_t_click: one finite, paced native action queue from Ctrl-T + left click.
//
// Clicking a hostile in system view while holding Ctrl-T queues it and the matching hostiles nearest it - same
// hull, level, system and instance - on the selected ship's native action queue, one addition every 750 ms, up
// to what the queue can still hold. The batch is finite: it never refills and never searches for replacements.
//
// The game's own tap processing does the hit-testing, drag rejection and UI rejection, so the gesture is the
// ordinary click with the chord held; the OnPOIClick hook only reads what the click selected. Capacity, count
// and validity come straight from the ActionQueueManager - QueueableActionCountContext, which the combat
// preview binds, is a UI facade over those same calls - so neither the preview nor the screen the player is
// looking at takes part in the batch. Escape in system view, losing the selection, the ship leaving the system
// or a target going invalid ends the batch; whatever was already added stays queued.

#include "config.h"
#include "features/features.h"
#include "features/hostile_queue_logic.h"

#include "game/app.h"
#include "game/fleet.h"
#include "game/navigation.h"
#include "game/queues.h"

#include <il2cpp/hook.h>
#include <spdlog/spdlog.h>
#include <unity/input.h>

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
{ hostile_batch.Cancel(); }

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
  if (!hull || fleet->IsDestroyed() || fleet->CurrentlyBattling() || fleet->IsInActionQueue()
      || fleet->BlockFromQueue())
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
  if (!hostile_queue::Eligible(clicked) || !own || !HostileSameAddress(own->address(), clicked))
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
  auto ids = hostile_queue::Select(clicked, candidates, capacity, count);
  if (hostile_batch.Start(player->Id(), clicked, std::move(ids), capacity, count, HostileMilliseconds()))
    spdlog::info("[HostileQueueSelection] Scheduled {} targets for ship {} (queue {}/{}, interval {} ms)",
                 hostile_batch.ids.size(), player->Id(), count, capacity, hostile_queue::PacedBatch::IntervalMs);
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
  if (!hostile_queue::Eligible(live) || live.hull != seed.hull || live.level != seed.level || live.galaxy != seed.galaxy
      || live.system != seed.system || live.instance != seed.instance) {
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

void NavigationManager_OnPOIClick_Hook(auto original, NavigationManager* _this, POI* poi)
{
  original(_this, poi);
  if (!Config::Get().control.hostile_queue_t_click || !poi)
    return;
  // Fleet POIs are interactable type 5 in the client's catalog.
  if (poi->InteractableType() != 5)
    return;
  const auto id = poi->ID();
  if (id <= 0)
    return;
  unity::Key::Poll();
  const bool chord = unity::Key::Pressed(unity::KeyCode::T)
                     && (unity::Key::Pressed(unity::KeyCode::LeftControl)
                         || unity::Key::Pressed(unity::KeyCode::RightControl));
  if (!chord || unity::Key::IsInputFocused())
    return;
  // An in-flight batch belongs to an earlier click; only a completed new gesture replaces it.
  CancelHostileBatch("new Ctrl-T-click request");
  StartHostileBatch(id);
}

void ActionQueueManager_ClearQueue_HostileHook(auto original, ActionQueueManager* _this, FleetPlayerData* player)
{
  CancelHostileBatch("native queue cleared");
  original(_this, player);
}

void HostileQueueFrame()
{
  if (!Config::Get().control.hostile_queue_t_click) {
    CancelHostileBatch("feature disabled");
    return;
  }
  // Escape is the stop gesture, but only in system view, where the feature acts; everywhere else the batch
  // finishes on its own, since nothing about the additions depends on the screen the player is looking at.
  if (Hub::CurrentSection() == SectionID::Navigation_System && unity::Key::Pressed(unity::KeyCode::Escape)) {
    CancelHostileBatch("Escape");
    return;
  }
  ProcessHostileBatch();
}

bool InstallHostileQueueSelection()
{
  // Missing negative predicates would otherwise read as false and permit an unsafe native addition.
  using Fleet = FleetDeployedData::Class;
  if (!Fleet::HasProperty<"IsDestroyed", bool>() || !Fleet::HasProperty<"CurrentlyBattling", bool>()
      || !Fleet::HasProperty<"IsInActionQueue", bool>() || !Fleet::HasProperty<"BlockFromQueue", bool>()) {
    spdlog::warn("[HostileQueueSelection] Required target exclusion predicates unavailable; disabled");
    return false;
  }
  il2cpp::HookSet hooks("HostileQueueSelection");
  IL2CPP_STAGE(hooks, NavigationManager::Class::Method<void(POI*)>("OnPOIClick"), NavigationManager_OnPOIClick_Hook);
  IL2CPP_STAGE(hooks, ActionQueueManager::Class::Method<void(FleetPlayerData*)>("ClearQueue"),
               ActionQueueManager_ClearQueue_HostileHook);
  return hooks.Commit();
}
} // namespace

const Feature kHostileQueueSelection{"HostileQueueSelection", &Config::Patches::hostilequeueselectionhooks,
                                     InstallHostileQueueSelection, HostileQueueFrame, ResetHostileQueueSelection};
