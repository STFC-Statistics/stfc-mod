// [shortcuts] debug_probe_preset_write: the probe and queue groundwork for officer-preset writes, installed with
// [patches] testpatches. The shortcut queues a name-toggle write of the first occupied preset slot — a trailing
// " !" marker appended or stripped, reversible by pressing again — and the frame function runs queued writes one
// at a time, so writes relayed from outside the game can later be serialized here.

#include "config.h"
#include "features/features.h"
#include "shortcuts.h"

#include "game/fleet.h"
#include "game/officers.h"
#include "game/server.h"

#include <il2cpp/il2cpp.h>
#include <spdlog/spdlog.h>
#include <unity/core.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <format>
#include <string>
#include <vector>

namespace
{
// --- The write queue ---

// One preset write, copied out of managed memory whole: a queued write never references game objects, so it
// survives the frame it was queued on. The executor being probed towards fills these in from relayed requests.
struct PendingPresetWrite {
  std::string          name;
  int32_t              order   = 0;
  int64_t              slot_id = 0;
  std::vector<int64_t> officer_ids;
};

// Writes wait in the deque while one is in flight. Completion is a fixed window for now: with a null callback
// container the game sends no signal the mod sees, and verifying the write belongs to the real executor.
std::deque<PendingPresetWrite>        preset_write_queue;
std::chrono::steady_clock::time_point preset_write_in_flight;

constexpr std::chrono::seconds kPresetWriteWindow{2};

std::string JoinOfficerIds(const std::vector<int64_t>& ids)
{
  std::string text;
  for (const int64_t id : ids) {
    if (!text.empty())
      text += ", ";
    text += std::to_string(id);
  }
  return text;
}

// The params of `slot_id` as the manager currently holds them, or null when the slot or its params are gone.
OfficerPresetSlotParams* FindPresetSlotParams(OfficerManager* manager, int64_t slot_id)
{
  for (auto* slot : il2cpp::Items(manager->PresetSlots()))
    if (slot && slot->Id() == slot_id)
      return slot->OfficerPresetSlotParams();
  return nullptr;
}

std::string DescribePresetSlotParams(OfficerPresetSlotParams* params)
{
  if (!params)
    return "<none>";
  auto*     ids   = params->OfficerIds();
  const int count = ids ? ids->Count() : -1;
  return std::format("\"{}\" order {} with {} officer(s)", il2cpp::ToUtf8(params->Name()), params->Order(), count);
}

// Runs one write, logged heavily: whether the client tolerates a null CallbackContainer<int>, and a genuine
// List<long> for the officer ids, is what the probe is for.
void ExecutePresetWrite(const PendingPresetWrite& write)
{
  auto* manager = OfficerManager::Existing();
  if (!manager || !unity::Alive(manager)) {
    spdlog::warn("[PresetWrite] dropping the write for slot {}: no officer manager", write.slot_id);
    return;
  }
  // Object identity before the call: whether the save path mutates the local slots at once is unconfirmed, and a
  // no-op write only tells through the pointers.
  auto* before = FindPresetSlotParams(manager, write.slot_id);

  auto* ids = OfficerManager::NewOfficerIdList(write.officer_ids);
  if (!ids) {
    spdlog::warn("[PresetWrite] dropping the write for slot {}: could not build the List<long> of officer ids",
                 write.slot_id);
    return;
  }
  spdlog::info("[PresetWrite] calling SaveOfficerPreset: slot {}, name \"{}\", order {}, officers [{}], null "
               "callbacks",
               write.slot_id, write.name, write.order, JoinOfficerIds(write.officer_ids));
  const auto result =
      manager->TrySaveOfficerPreset(il2cpp::NewString(write.name), write.order, write.slot_id, ids, nullptr);
  if (result) {
    spdlog::info("[PresetWrite] SaveOfficerPreset returned without a managed exception; the write is "
                 "fire-and-forget, so convergence comes with the next EntitySlotsData push");
  } else {
    spdlog::warn("[PresetWrite] SaveOfficerPreset threw or is missing (see the [IL2CPP] report); the null "
                 "CallbackContainer tolerance and the officerIds list type are unconfirmed");
  }

  auto* after = FindPresetSlotParams(manager, write.slot_id);
  spdlog::info("[PresetWrite] slot {} local params {} -> {}; reads {}", write.slot_id, static_cast<void*>(before),
               static_cast<void*>(after), DescribePresetSlotParams(after));
}

void PresetWriteFrame()
{
  if (preset_write_in_flight != std::chrono::steady_clock::time_point{}) {
    if (std::chrono::steady_clock::now() - preset_write_in_flight < kPresetWriteWindow)
      return;
    preset_write_in_flight = {};
    spdlog::debug("[PresetWrite] write window elapsed; {} write(s) still queued", preset_write_queue.size());
  }
  if (preset_write_queue.empty())
    return;
  auto write = std::move(preset_write_queue.front());
  preset_write_queue.pop_front();
  // In flight before the call, so even a failed write serializes the next one instead of hammering the server.
  preset_write_in_flight = std::chrono::steady_clock::now();
  ExecutePresetWrite(write);
}

void ResetPresetWrite()
{
  preset_write_queue.clear();
  preset_write_in_flight = {};
}

// --- The probe ---

// Queues a no-op write of the first occupied preset slot: its own current name, order and officers written back.
void ProbePresetWrite()
{
  auto* manager = OfficerManager::Existing();
  if (!manager || !unity::Alive(manager)) {
    spdlog::warn("[PresetWrite] probe: no officer manager yet");
    return;
  }
  EntitySlot* chosen = nullptr;
  for (auto* slot : il2cpp::Items(manager->PresetSlots())) {
    if (slot && slot->OfficerPresetSlotParams()) {
      chosen = slot;
      break;
    }
  }
  if (!chosen) {
    spdlog::warn("[PresetWrite] probe: no occupied officer-preset slot; save a preset in game first");
    return;
  }
  auto*     params = chosen->OfficerPresetSlotParams();
  // A no-op write is invisible server-side in every outcome, so it can never prove the roundtrip. The probe
  // toggles a trailing " !" marker instead: the write changing the name is reversible by pressing again, and
  // convergence shows in the next press's read-back (and in the synced slot records) either way.
  std::string name = il2cpp::ToUtf8(params->Name());
  if (name.size() >= 2 && name.compare(name.size() - 2, 2, " !") == 0)
    name.resize(name.size() - 2);
  else
    name += " !";
  PendingPresetWrite write{
      .name    = name,
      .order   = params->Order(),
      .slot_id = chosen->Id(),
  };
  for (const int64_t id : il2cpp::Items(params->OfficerIds()))
    write.officer_ids.push_back(id);
  spdlog::info("[PresetWrite] probe: queueing a toggle write of slot {}: name \"{}\", order {}, officers [{}]",
               write.slot_id, write.name, write.order, JoinOfficerIds(write.officer_ids));
  preset_write_queue.push_back(std::move(write));
}
} // namespace

bool PresetWriteShortcuts()
{
  if (!Shortcut::IsDown(Action::kDebugProbePresetWrite))
    return false;
  ProbePresetWrite();
  return true;
}

const Feature kPresetWrite{"PresetWrite", &Config::Patches::testpatches, nullptr, PresetWriteFrame,
                           ResetPresetWrite};
