#pragma once

// The command-plane JSON model: validation and timestamp conversion without threads, HTTP, or game state. The
// heartbeat transport lives in commands.cc; keeping this pure lets the sync tests pin the wire contract.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace data_sync
{
struct PresetCommandContent {
  std::string          name;
  int32_t              order = 0;
  std::vector<int64_t> officer_ids;

  bool operator==(const PresetCommandContent&) const = default;
};

struct PresetCommand {
  std::string command_id;
  std::string player_id;
  // Seconds since the Unix epoch. Commands at or before this time are expired.
  int64_t                             expires_at = 0;
  int64_t                             slot_id    = 0;
  PresetCommandContent                content;
  std::optional<PresetCommandContent> precondition;
};

enum class PresetCommandParse {
  kValid,
  kMalformed,
  kExpired,
  kForeignPlayer,
};

struct PresetCommandParseResult {
  PresetCommandParse status = PresetCommandParse::kMalformed;
  PresetCommand      command;
  // A short fixed explanation for statuses other than kValid. Never carries attacker-controlled text.
  std::string detail;
};

// Validates one object from a heartbeat response's commands array. `player_id` is the local player the heartbeat
// claimed, and `now` seconds since the Unix epoch. Int64 fields are decimal strings exactly as the contract pins
// them; JSON numbers are rejected rather than rounded through a double.
PresetCommandParseResult ParsePresetCommand(const nlohmann::json& command, const std::string& player_id, int64_t now);

// ISO-8601 UTC seconds. Accepts the forms the services emit: optional fraction, Z or a ±HH:MM offset; a missing
// zone is read as UTC, matching the game server's timestamps.
std::optional<int64_t> ParseIso8601Utc(std::string_view timestamp);
// "YYYY-MM-DDTHH:MM:SSZ", or empty for a time outside the platform's representation.
std::string FormatIso8601Utc(int64_t seconds);
} // namespace data_sync
