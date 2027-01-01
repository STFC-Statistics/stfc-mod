// The command plane's transport: one lightweight heartbeat thread per sync target. Heartbeats carry presence and
// executor telemetry upstream, pending commands come downstream in the response body, and terminal outcomes return
// through the ordinary record-upload machinery as command_report journal records.

#include "sync/command_model.h"
#include "sync/sync.h"

#include "features/features.h"
#include "version.h"

#include <cpr/cpr.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

namespace data_sync
{
namespace
{
  constexpr std::chrono::seconds      kHeartbeatInterval{10};
  constexpr std::chrono::milliseconds kHeartbeatWake{500};

  int64_t UnixSecondsNow()
  {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
  }

  const std::string& CommandInstanceId()
  {
    // Leaked, like the other thread-shared sync state: a detached heartbeat can still be inside a request during
    // process exit and must never read a destroyed static.
    static const auto& id = *new std::string(NewUuid());
    return id;
  }

  // --- Exactly-once command tracking ---

  struct CommandEntry {
    bool duplicate_logged = false;
  };

  // Shared by every heartbeat thread. Commands are deduped globally rather than per target: the write executor is
  // global to the game process, so the same command must not execute twice because two configured endpoints both
  // delivered it. `active` holds accepted commands until their terminal report is queued. `completed` is the
  // bounded redelivery memory the contract asks for; it is per process, matching the exactly-once boundary.
  struct CommandTracker {
    std::mutex                                    mutex;
    std::unordered_map<std::string, CommandEntry> active;
    std::unordered_map<std::string, CommandEntry> completed;
    std::deque<std::string>                       completed_order;
  };

  CommandTracker& Tracker()
  {
    static auto& tracker = *new CommandTracker; // Leaked, like the detached heartbeat threads.
    return tracker;
  }

  bool ClaimCommand(const std::string& command_id)
  {
    auto&            tracker = Tracker();
    std::scoped_lock lock(tracker.mutex);
    if (tracker.active.contains(command_id) || tracker.completed.contains(command_id))
      return false;
    tracker.active.emplace(command_id, CommandEntry{});
    return true;
  }

  // True once per command per process, so expected at-least-once redelivery does not fill the log every heartbeat.
  bool NoteDuplicate(const std::string& command_id)
  {
    auto&            tracker = Tracker();
    std::scoped_lock lock(tracker.mutex);
    const auto       entry = [&](std::unordered_map<std::string, CommandEntry>& entries) {
      const auto found = entries.find(command_id);
      return found == entries.end() ? nullptr : &found->second;
    };
    auto* state = entry(tracker.active);
    if (!state)
      state = entry(tracker.completed);
    if (!state)
      return false;
    return !std::exchange(state->duplicate_logged, true);
  }

  void CompleteCommand(const std::string& command_id)
  {
    auto&            tracker = Tracker();
    std::scoped_lock lock(tracker.mutex);
    const auto       active = tracker.active.find(command_id);
    CommandEntry     entry{.duplicate_logged = active != tracker.active.end() && active->second.duplicate_logged};
    tracker.active.erase(command_id);
    if (tracker.completed.contains(command_id))
      return;
    tracker.completed.emplace(command_id, entry);
    tracker.completed_order.push_back(command_id);
    while (tracker.completed_order.size() > kRecentCommandReports) {
      tracker.completed.erase(tracker.completed_order.front());
      tracker.completed_order.pop_front();
    }
  }

  // Reports are ordinary records. The stream itself is enabled by the same per-target commands flag, so a target
  // that can deliver commands always receives their outcomes; there is no separate category that could silently
  // filter them out. `pid` and `type` are stamped by RecordStore like every other record.
  void ReportCommand(const std::string& command_id, const std::string& expected_player, const std::string& status,
                     const std::string& detail)
  {
    {
      auto&            tracker = Tracker();
      std::scoped_lock lock(tracker.mutex);
      if (tracker.completed.contains(command_id)) {
        logging::Debug("command", command_id, "not reporting {} again", status);
        return;
      }
    }
    // RecordStore stamps reports with the current session's pid. Never let an outcome from one account become a
    // report attributed to another after a login race; losing that report is safer than misattributing it.
    if (!expected_player.empty() && PlayerIdentity() != expected_player) {
      // Leave the id active: the next session boundary forgets it, and idempotent redelivery can then produce a
      // correctly attributed report instead of this outcome disappearing silently.
      logging::Error("command", command_id, "not reporting {} for a player that is no longer logged in", status);
      return;
    }
    RecordSet records;
    records[json(command_id)] = {{"command_id", command_id},
                                 {"status", status},
                                 {"detail", detail},
                                 {"reported_at", FormatIso8601Utc(UnixSecondsNow())}};
    Publish(Stream::kCommandReports, std::move(records), SessionGeneration());
    CompleteCommand(command_id);
    logging::Debug("command", command_id, "reported {}: {}", status, detail);
  }

  // The slot's content as the sync record store holds it: server-acknowledged wire truth. The manager's object
  // graph re-materializes lazily and can lag the server for minutes, so write verification reads both — this
  // source converges within seconds of SaveOfficerPreset. Runs on the game thread inside the executor's frame.
  std::optional<OfficerPresetWriteContent> ReadSyncedPresetSlot(int64_t slot_id)
  {
    const auto record = LoadRecord(Stream::kSlots, json(slot_id), SessionGeneration());
    if (!record)
      return std::nullopt;
    const auto params = record->find("params");
    if (params == record->end() || !params->is_object())
      return std::nullopt;
    const auto name     = params->find("name");
    const auto order    = params->find("order");
    const auto officers = params->find("officer_ids");
    if (name == params->end() || !name->is_string() || order == params->end() || !order->is_number() ||
        officers == params->end() || !officers->is_array())
      return std::nullopt;
    OfficerPresetWriteContent content;
    content.name  = name->get<std::string>();
    content.order = order->get<int32_t>();
    for (const auto& id : *officers) {
      if (!id.is_number())
        return std::nullopt;
      content.officer_ids.push_back(id.get<int64_t>());
    }
    return content;
  }

  void EnqueueCommand(PresetCommand command, const std::string& label)
  {
    const auto                command_id = command.command_id;
    const auto                player_id  = command.player_id;
    OfficerPresetWriteRequest request;
    request.slot_id             = command.slot_id;
    request.content.name        = std::move(command.content.name);
    request.content.order       = command.content.order;
    request.content.officer_ids = std::move(command.content.officer_ids);
    request.command_id          = command_id;
    request.player_id           = std::move(command.player_id);
    request.expires_at          = command.expires_at;
    request.wire_read           = &ReadSyncedPresetSlot;
    if (command.precondition) {
      request.precondition = OfficerPresetWriteContent{.name        = std::move(command.precondition->name),
                                                       .order       = command.precondition->order,
                                                       .officer_ids = std::move(command.precondition->officer_ids)};
    }
    request.report = [command_id, player_id](const std::string& status, const std::string& detail) {
      ReportCommand(command_id, player_id, status, detail);
    };
    QueueOfficerPresetWrite(std::move(request));
    logging::Debug("command", label, "queued officer-preset write {}", command_id);
  }

  void IngestCommand(const json& raw, const std::string& player_id, const std::string& label, int64_t now)
  {
    auto       parsed     = ParsePresetCommand(raw, player_id, now);
    const auto command_id = parsed.command.command_id;
    if (parsed.status == PresetCommandParse::kForeignPlayer) {
      // Foreign commands are never reported back: their outcome belongs to the player they name, not this session.
      // They are not remembered as completed either, so the same command can still execute if this process later
      // logs into the player it actually targets.
      logging::Error("command", label, "dropping {}: {}", command_id.empty() ? "<unidentified>" : command_id,
                     parsed.detail);
      return;
    }
    if (command_id.empty()) {
      logging::Error("command", label, "dropping a malformed command without a command_id: {}", parsed.detail);
      return;
    }
    if (!ClaimCommand(command_id)) {
      if (NoteDuplicate(command_id))
        logging::Debug("command", label, "{} is already active or reported; dropping redelivery", command_id);
      return;
    }

    if (parsed.status == PresetCommandParse::kValid) {
      EnqueueCommand(std::move(parsed.command), label);
      return;
    }
    const auto* status = parsed.status == PresetCommandParse::kExpired ? "expired" : "malformed";
    logging::Error("command", label, "dropping {} as {}: {}", command_id, status, parsed.detail);
    ReportCommand(command_id, player_id, status, parsed.detail);
  }

  // False only when the response envelope itself is unusable. Malformed entries are dropped individually, with a
  // report when their command id is known, because one bad entry must not hide the rest.
  bool HandleHeartbeatResponse(const std::string& text, const std::string& player_id, const std::string& label)
  {
    if (text.find_first_not_of(" \t\r\n") == std::string::npos)
      return true;
    const auto body = json::parse(text, nullptr, false);
    if (body.is_discarded() || !body.is_object())
      return false;
    const auto commands = body.find("commands");
    if (commands == body.end())
      return true;
    if (!commands->is_array())
      return false;
    const auto now = UnixSecondsNow();
    for (const auto& command : *commands)
      IngestCommand(command, player_id, label, now);
    return true;
  }

  struct HeartbeatContext {
    SyncTargetConfig config;
    uint64_t         revision = 0;
    std::string      player_id;
    std::string      game_version;
  };
} // namespace

void ResetCommandTracking()
{
  auto&            tracker = Tracker();
  std::scoped_lock lock(tracker.mutex);
  tracker.active.clear();
}

// The registry owns the target; like UploadTarget, this thread borrows it per iteration and ends after a removed
// target's weak pointer expires. It is started for every target even when commands is off so a settings reload can
// switch the loop on without thread-management side effects.
void HeartbeatTarget(std::weak_ptr<Delivery> target, std::string name)
{
  auto&                         state = State();
  std::unique_ptr<cpr::Session> http;
  uint64_t                      configured = 0;
  Clock::time_point             next_beat;
  bool                          failure_logged = false;

  const auto note_failure = [&](const std::string& detail) {
    if (!failure_logged)
      logging::Error("heartbeat", name, "{}; trying again", detail);
    failure_logged = true;
  };
  const auto note_success = [&] {
    if (failure_logged)
      logging::Debug("heartbeat", name, "recovered");
    failure_logged = false;
  };

  for (;;) {
    try {
      HeartbeatContext context;
      {
        std::scoped_lock lock(state.mutex);
        const auto       delivery = target.lock();
        if (!delivery)
          return;
        context.config       = delivery->Config();
        context.revision     = delivery->Revision();
        context.player_id    = state.records.PlayerId();
        context.game_version = state.session.version;
      }

      if (!context.config.commands || context.player_id.empty()) {
        next_beat = Clock::now();
        std::this_thread::sleep_for(kHeartbeatWake);
        continue;
      }
      const auto now = Clock::now();
      if (now < next_beat) {
        std::this_thread::sleep_for(std::min<Clock::duration>(kHeartbeatWake, next_beat - now));
        continue;
      }
      next_beat = now + kHeartbeatInterval;

      const auto executor  = OfficerPresetWriteExecutorStatus();
      const json heartbeat = {{"type", "heartbeat"},
                              {"player", context.player_id},
                              {"mod_version", VER_FILE_VERSION_STR},
                              {"game_version", context.game_version},
                              {"instance_id", CommandInstanceId()},
                              {"executor", {{"busy", executor.busy}, {"queue_depth", executor.queue_depth}}}};

      std::string failure;
      if (!http || configured != context.revision) {
        http       = NewTargetSession(context.config);
        configured = context.revision;
      }
      http->SetBody(cpr::Body{heartbeat.dump()});
      const auto response = http->Post();
      if (response.status_code < 200 || response.status_code >= 300) {
        const auto& detail = response.error.message.empty() ? response.status_line : response.error.message;
        failure            = fmt::format("failed ({}): {}", response.status_code, detail);
      } else {
        // Like an upload acknowledgement, a slow heartbeat answers for the configuration and player it started
        // with. If either changed meanwhile, its command channel is stale and must not reach the executor.
        bool current = false;
        {
          std::scoped_lock lock(state.mutex);
          const auto       delivery = target.lock();
          current = delivery && delivery->Revision() == context.revision && delivery->Config().commands
                    && state.records.PlayerId() == context.player_id;
        }
        if (!current)
          logging::Debug("heartbeat", name, "dropping a response that finished after the target or player changed");
        else if (!HandleHeartbeatResponse(response.text, context.player_id, name))
          failure = "the response body is malformed";
        else
          logging::Debug("heartbeat", name, "sent for {} in {:.0f} ms", context.player_id, response.elapsed * 1'000);
      }

      if (failure.empty())
        note_success();
      else
        note_failure(failure);
      // A slow request must not turn into back-to-back posts once it answers near the timeout.
      next_beat = std::max(next_beat, Clock::now() + std::chrono::seconds(1));
    } catch (const std::exception& e) {
      note_failure(fmt::format("failed: {}", e.what()));
      next_beat = Clock::now() + kHeartbeatInterval;
    } catch (...) {
      note_failure("failed with an unknown exception");
      next_beat = Clock::now() + kHeartbeatInterval;
    }
  }
}
} // namespace data_sync
