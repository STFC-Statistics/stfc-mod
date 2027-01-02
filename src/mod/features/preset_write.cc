// [shortcuts] debug_probe_preset_write: the probe and executor for officer-preset writes, installed with
// [patches] testpatches. The shortcut queues a reversible name-toggle write of the first occupied preset slot.
// Other threads can queue writes as well; the frame function serializes them on the game thread, verifies
// convergence in local slot state, and reports command outcomes back through their callbacks.

#include "config.h"
#include "features/features.h"
#include "shortcuts.h"

#include "game/fleet.h"
#include "game/officers.h"
#include "game/server.h"

#include <il2cpp/il2cpp.h>
#include <spdlog/spdlog.h>
#include <unity/core.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace
{
// --- The write queue ---

// Writes wait in the deque while one is in flight. Network threads only append under the mutex; the in-flight
// write itself belongs to the game thread alone. Completion is convergence in the manager's local slot state, not
// the fire-and-forget SaveOfficerPreset call returning.
//
// The queue state is leaked deliberately: heartbeat threads are detached and can still append or read telemetry
// while process exit runs static destructors.
std::mutex&                            preset_write_mutex = *new std::mutex;
std::deque<OfficerPresetWriteRequest>& preset_write_queue = *new std::deque<OfficerPresetWriteRequest>;
std::atomic<bool>&                     preset_write_busy  = *new std::atomic<bool>(false);
std::chrono::steady_clock::time_point  preset_write_last_started;

struct InFlightPresetWrite {
  OfficerPresetWriteRequest             write;
  std::chrono::steady_clock::time_point started;
};
std::optional<InFlightPresetWrite> preset_write_in_flight;

constexpr std::chrono::seconds kPresetWriteSpacing{2};
constexpr std::chrono::seconds kPresetWriteVerifyTimeout{15};

std::string JoinPresetWriteOfficerIds(const std::vector<int64_t>& ids)
{
  std::string text;
  for (const int64_t id : ids) {
    if (!text.empty())
      text += ", ";
    text += std::to_string(id);
  }
  return text;
}

std::string DescribePresetWriteContent(const OfficerPresetWriteContent& content)
{
  return std::format("\"{}\" order {} with {} officer(s)", content.name, content.order, content.officer_ids.size());
}

std::vector<int64_t> CopyPresetWriteOfficerIds(il2cpp::List<int64_t>* ids)
{
  std::vector<int64_t> result;
  if (!ids)
    return result;
  for (const int64_t id : il2cpp::Items(ids))
    result.push_back(id);
  return result;
}

// The content of `slot_id` as the manager currently holds it, or nothing when the slot or its params are gone.
std::optional<OfficerPresetWriteContent> ReadPresetSlotContent(OfficerManager* manager, int64_t slot_id)
{
  auto* slots = manager->PresetSlots();
  if (!slots)
    return std::nullopt;
  for (auto* slot : il2cpp::Items(slots)) {
    if (!slot || slot->Id() != slot_id)
      continue;
    auto* params = slot->OfficerPresetSlotParams();
    if (!params)
      return std::nullopt;
    return OfficerPresetWriteContent{.name        = il2cpp::ToUtf8(params->Name()),
                                     .order       = params->Order(),
                                     .officer_ids = CopyPresetWriteOfficerIds(params->OfficerIds())};
  }
  return std::nullopt;
}

int64_t PresetWriteUnixSeconds()
{
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// The local player's canonical id as the game currently knows it, empty before the profile is available. Game
// thread only. This is the executor's defense against a queued command crossing into another account's session.
std::string PresetWritePlayerId()
{
  auto* manager = UserProfileManager::Existing();
  if (!manager || !unity::Alive(manager))
    return {};
  auto* profile = manager->GetLocalUserProfile();
  return profile ? il2cpp::ToUtf8(profile->UserId()) : std::string{};
}

// Terminal reports are a convenience for the command channel, not a reason to bring the game down. The callback
// itself is mod code, but a fault in it still must never escape into the frame tick.
void ReportPresetWriteTerminal(const OfficerPresetWriteRequest& write, const std::string& status,
                               const std::string& detail)
{
  if (!write.report)
    return;
  try {
    write.report(status, detail);
  } catch (const std::exception& e) {
    spdlog::error("[PresetWrite] reporting command {} as {} failed: {}", write.command_id, status, e.what());
  } catch (...) {
    spdlog::error("[PresetWrite] reporting command {} as {} failed with an unknown exception", write.command_id,
                  status);
  }
}

void CompletePresetWriteBeforeWrite(const OfficerPresetWriteRequest& write, const std::string& status,
                                    const std::string& detail)
{
  if (!write.command_id.empty())
    spdlog::warn("[PresetWrite] command {} for slot {} is {}: {}", write.command_id, write.slot_id, status, detail);
  else
    spdlog::warn("[PresetWrite] dropping the write for slot {}: {}", write.slot_id, detail);
  ReportPresetWriteTerminal(write, status, detail);
}

// Ends verification before invoking the callback, so even a throwing report cannot make the write report twice or
// block the queue behind itself.
void FinishPresetWriteInFlight(const std::string& status, const std::string& detail)
{
  if (!preset_write_in_flight)
    return;
  auto write = std::move(preset_write_in_flight->write);
  preset_write_in_flight.reset();
  preset_write_busy = false;
  if (!write.command_id.empty())
    spdlog::info("[PresetWrite] command {} for slot {} is {}: {}", write.command_id, write.slot_id, status, detail);
  else
    spdlog::info("[PresetWrite] probe write of slot {} is {}: {}", write.slot_id, status, detail);
  ReportPresetWriteTerminal(write, status, detail);
}

// Starts one queued write after its local preconditions. A write that fails before SaveOfficerPreset is terminal at
// once and does not consume verification time; one the call accepts stays in flight until convergence or timeout.
void StartPresetWrite(OfficerPresetWriteRequest write, std::chrono::steady_clock::time_point now)
{
  if (write.expires_at != 0 && write.expires_at <= PresetWriteUnixSeconds()) {
    CompletePresetWriteBeforeWrite(write, "expired", "command expired before execution");
    return;
  }
  if (!write.player_id.empty() && PresetWritePlayerId() != write.player_id) {
    CompletePresetWriteBeforeWrite(write, "failed", "command's player is not logged in");
    return;
  }

  auto* manager = OfficerManager::Existing();
  if (!manager || !unity::Alive(manager)) {
    CompletePresetWriteBeforeWrite(write, "failed", "officer manager is unavailable");
    return;
  }
  // Existence and the precondition both evaluate against the freshest available slot state. The synced wire
  // record strictly dominates the manager's object graph here: both update from the same server pushes, but the
  // sync layer observes them at hook time while the graph re-materializes lazily — for a write-after-write chain
  // the graph can still show the pre-write content minutes later. When the command channel provides no wire
  // record (probe writes, or a slot the login fetch never captured) the local graph is the fallback.
  std::optional<OfficerPresetWriteContent> current;
  bool                                   current_is_wire = false;
  if (write.wire_read) {
    current         = write.wire_read(write.slot_id);
    current_is_wire = current.has_value();
  }
  if (!current) {
    current = ReadPresetSlotContent(manager, write.slot_id);
    if (!current) {
      // The preset list is a snapshot the screen normally builds on open. Build it headlessly instead: the same
      // cache read, without the UI. Slots themselves arrive with the login fetch, so this rarely needs the wire.
      if (manager->TryGetOfficerPresets()) {
        spdlog::info("[PresetWrite] materialized the preset slot list without the Officer Presets screen");
        current = ReadPresetSlotContent(manager, write.slot_id);
      }
    }
  }
  if (!current) {
    CompletePresetWriteBeforeWrite(write, "failed", "slot is not available locally");
    return;
  }
  if (write.precondition && *current != *write.precondition) {
    spdlog::warn("[PresetWrite] command {} precondition mismatch for slot {}: {} {}, expected {}",
                 write.command_id, write.slot_id, current_is_wire ? "synced" : "local",
                 DescribePresetWriteContent(*current), DescribePresetWriteContent(*write.precondition));
    CompletePresetWriteBeforeWrite(write, "precondition_failed",
                                   "current slot content does not match the precondition");
    return;
  }

  auto* ids = OfficerManager::NewOfficerIdList(write.content.officer_ids);
  if (!ids) {
    CompletePresetWriteBeforeWrite(write, "failed", "could not build the officer id list");
    return;
  }
  spdlog::info("[PresetWrite] calling SaveOfficerPreset: slot {}, name \"{}\", order {}, officers [{}]",
               write.slot_id, write.content.name, write.content.order,
               JoinPresetWriteOfficerIds(write.content.officer_ids));
  // In flight before the call, so even a failed write serializes the next one instead of hammering the server.
  preset_write_last_started = now;
  const auto result         = manager->TrySaveOfficerPreset(il2cpp::NewString(write.content.name), write.content.order,
                                                            write.slot_id, ids, nullptr);
  if (!result) {
    CompletePresetWriteBeforeWrite(write, "failed", "SaveOfficerPreset threw or is missing");
    return;
  }

  preset_write_busy = true;
  preset_write_in_flight.emplace(InFlightPresetWrite{.write = std::move(write), .started = now});
  spdlog::info("[PresetWrite] SaveOfficerPreset returned without a managed exception; waiting up to {} seconds "
               "for the slot to converge",
               kPresetWriteVerifyTimeout.count());
}

void VerifyPresetWrite(std::chrono::steady_clock::time_point now)
{
  if (!preset_write_in_flight)
    return;
  const auto& in_flight = *preset_write_in_flight;
  if (now - in_flight.started >= kPresetWriteVerifyTimeout) {
    FinishPresetWriteInFlight("failed", "write did not converge within 15 seconds");
    return;
  }
  if (!in_flight.write.player_id.empty() && PresetWritePlayerId() != in_flight.write.player_id) {
    FinishPresetWriteInFlight("failed", "player session changed before verification");
    return;
  }
  auto* manager = OfficerManager::Existing();
  if (manager && unity::Alive(manager)) {
    const auto current = ReadPresetSlotContent(manager, in_flight.write.slot_id);
    if (current && *current == in_flight.write.content) {
      FinishPresetWriteInFlight("completed", "write verified in local slot state");
      return;
    }
  }
  // The manager's objects re-materialize lazily and can lag the server for minutes; wire truth converges within
  // seconds. Either source may confirm — neither can show the written content unless the write roundtripped.
  if (in_flight.write.wire_read) {
    const auto synced = in_flight.write.wire_read(in_flight.write.slot_id);
    if (synced && *synced == in_flight.write.content)
      FinishPresetWriteInFlight("completed", "write verified in synced slot state");
  }
}

void PresetWriteFrame()
{
  const auto now = std::chrono::steady_clock::now();
  VerifyPresetWrite(now);
  if (preset_write_in_flight || now - preset_write_last_started < kPresetWriteSpacing)
    return;

  std::optional<OfficerPresetWriteRequest> next;
  {
    std::scoped_lock lock(preset_write_mutex);
    if (preset_write_queue.empty())
      return;
    next = std::move(preset_write_queue.front());
    preset_write_queue.pop_front();
  }
  StartPresetWrite(std::move(*next), now);
}

void ResetPresetWrite()
{
  std::vector<OfficerPresetWriteRequest> abandoned;
  if (preset_write_in_flight)
    abandoned.push_back(std::move(preset_write_in_flight->write));
  {
    std::scoped_lock lock(preset_write_mutex);
    while (!preset_write_queue.empty()) {
      abandoned.push_back(std::move(preset_write_queue.front()));
      preset_write_queue.pop_front();
    }
  }
  preset_write_in_flight.reset();
  preset_write_busy         = false;
  preset_write_last_started = {};

  // A command that outlives its session can neither execute nor be verified by this mod instance. Failing it
  // terminally is more useful than leaving the site to infer an expiry, and the write itself is idempotent if it
  // already reached the server. The report path itself refuses a player who is no longer current, so a late reset
  // cannot attribute the outcome to a different account.
  for (const auto& write : abandoned) {
    if (!write.command_id.empty())
      spdlog::warn("[PresetWrite] command {} for slot {} is failed: game session ended before completion",
                   write.command_id, write.slot_id);
    ReportPresetWriteTerminal(write, "failed", "game session ended before completion");
  }
}

// --- The probe ---

// Queues a reversible write of the first occupied preset slot. Probe writes have no command id, so they produce no
// command reports, but they share the same serialization and verification path as remote commands.
void ProbePresetWrite()
{
  auto* manager = OfficerManager::Existing();
  if (!manager || !unity::Alive(manager)) {
    spdlog::warn("[PresetWrite] probe: no officer manager yet");
    return;
  }
  EntitySlot* chosen = nullptr;
  auto*       slots  = manager->PresetSlots();
  if (slots)
    for (auto* slot : il2cpp::Items(slots)) {
      if (slot && slot->OfficerPresetSlotParams()) {
        chosen = slot;
        break;
      }
    }
  if (!chosen) {
    spdlog::warn("[PresetWrite] probe: no occupied officer-preset slot; save a preset in game first");
    return;
  }
  auto*       params = chosen->OfficerPresetSlotParams();
  // A no-op write is invisible server-side in every outcome, so it can never prove the roundtrip. The probe
  // toggles a trailing " !" marker instead: the write changing the name is reversible by pressing again, and
  // convergence shows in read-back (and in the synced slot records) either way.
  std::string name = il2cpp::ToUtf8(params->Name());
  if (name.size() >= 2 && name.compare(name.size() - 2, 2, " !") == 0)
    name.resize(name.size() - 2);
  else
    name += " !";

  OfficerPresetWriteRequest write;
  write.slot_id             = chosen->Id();
  write.content.name        = std::move(name);
  write.content.order       = params->Order();
  write.content.officer_ids = CopyPresetWriteOfficerIds(params->OfficerIds());
  spdlog::info("[PresetWrite] probe: queueing a toggle write of slot {}: name \"{}\", order {}, officers [{}]",
               write.slot_id, write.content.name, write.content.order,
               JoinPresetWriteOfficerIds(write.content.officer_ids));
  QueueOfficerPresetWrite(std::move(write));
}
} // namespace

void QueueOfficerPresetWrite(OfficerPresetWriteRequest request)
{
  std::scoped_lock lock(preset_write_mutex);
  preset_write_queue.push_back(std::move(request));
}

OfficerPresetWriteStatus OfficerPresetWriteExecutorStatus()
{
  std::scoped_lock lock(preset_write_mutex);
  return {.busy = preset_write_busy.load(), .queue_depth = preset_write_queue.size()};
}

bool PresetWriteShortcuts()
{
  if (!Shortcut::IsDown(Action::kDebugProbePresetWrite))
    return false;
  ProbePresetWrite();
  return true;
}

const Feature kPresetWrite{"PresetWrite", &Config::Patches::testpatches, nullptr, PresetWriteFrame,
                           ResetPresetWrite};
