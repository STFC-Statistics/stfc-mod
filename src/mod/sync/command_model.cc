// Command-shape validation and ISO-8601 conversion, pinned by the sync tests.

#include "sync/command_model.h"
#include "text.h"

#include <charconv>
#include <chrono>
#include <ctime>
#include <format>
#include <limits>

namespace data_sync
{
namespace
{
  using json = nlohmann::json;

  const std::string* StringField(const json& object, const char* key)
  {
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? &found->get_ref<const std::string&>() : nullptr;
  }

  std::optional<int64_t> DecimalInt64(const json& value)
  {
    if (!value.is_string())
      return std::nullopt;
    const auto& text = value.get_ref<const std::string&>();
    if (text.empty())
      return std::nullopt;
    int64_t result          = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), result);
    if (error != std::errc{} || end != text.data() + text.size())
      return std::nullopt;
    return result;
  }

  std::optional<int32_t> Int32(const json& value)
  {
    int64_t number = 0;
    if (value.is_number_unsigned()) {
      const auto unsigned_number = value.get<uint64_t>();
      if (unsigned_number > static_cast<uint64_t>(std::numeric_limits<int32_t>::max()))
        return std::nullopt;
      number = static_cast<int64_t>(unsigned_number);
    } else if (value.is_number_integer()) {
      number = value.get<int64_t>();
    } else {
      return std::nullopt;
    }
    if (number < std::numeric_limits<int32_t>::min() || number > std::numeric_limits<int32_t>::max())
      return std::nullopt;
    return static_cast<int32_t>(number);
  }

  std::optional<std::vector<int64_t>> DecimalInt64Array(const json& value)
  {
    if (!value.is_array())
      return std::nullopt;
    std::vector<int64_t> result;
    for (const auto& item : value) {
      const auto parsed = DecimalInt64(item);
      if (!parsed)
        return std::nullopt;
      result.push_back(*parsed);
    }
    return result;
  }

  // The shared shape of payload and precondition.expected: the final or expected slot content. slot_id is not
  // part of a precondition, so it is validated by the payload caller instead.
  std::optional<PresetCommandContent> Content(const json& object)
  {
    const auto* name        = StringField(object, "name");
    const auto  order_field = object.find("order");
    const auto  ids_field   = object.find("officer_ids");
    if (!name || order_field == object.end() || ids_field == object.end())
      return std::nullopt;
    const auto order = Int32(*order_field);
    const auto ids   = DecimalInt64Array(*ids_field);
    if (!order || !ids)
      return std::nullopt;
    return PresetCommandContent{.name = *name, .order = *order, .officer_ids = std::move(*ids)};
  }

  std::optional<int> FixedDigits(std::string_view text, size_t at, size_t count)
  {
    if (text.size() < at + count)
      return std::nullopt;
    int result = 0;
    for (size_t i = 0; i < count; ++i) {
      const char c = text[at + i];
      if (c < '0' || c > '9')
        return std::nullopt;
      result = result * 10 + (c - '0');
    }
    return result;
  }
} // namespace

std::optional<int64_t> ParseIso8601Utc(std::string_view timestamp)
{
  if (timestamp.size() < 19)
    return std::nullopt;
  const auto base = ParseUtcTimestamp(timestamp.substr(0, 19));
  if (!base)
    return std::nullopt;

  size_t at = 19;
  if (at < timestamp.size() && timestamp[at] == '.') {
    ++at;
    const size_t first = at;
    while (at < timestamp.size() && timestamp[at] >= '0' && timestamp[at] <= '9')
      ++at;
    if (at == first)
      return std::nullopt;
  }
  if (at == timestamp.size())
    return base;
  if (timestamp[at] == 'Z' || timestamp[at] == 'z')
    return at + 1 == timestamp.size() ? base : std::nullopt;
  if (timestamp[at] != '+' && timestamp[at] != '-')
    return std::nullopt;

  const int  sign = timestamp[at++] == '+' ? 1 : -1;
  const auto hour = FixedDigits(timestamp, at, 2);
  if (!hour || *hour > 23)
    return std::nullopt;
  at += 2;
  if (at < timestamp.size() && timestamp[at] == ':')
    ++at;
  const auto minute = FixedDigits(timestamp, at, 2);
  if (!minute || *minute > 59)
    return std::nullopt;
  at += 2;
  if (at != timestamp.size())
    return std::nullopt;
  return *base - sign * (*hour * 3600 + *minute * 60);
}

std::string FormatIso8601Utc(int64_t seconds)
{
  const std::time_t value = static_cast<std::time_t>(seconds);
  std::tm           utc{};
#if _WIN32
  if (gmtime_s(&utc, &value) != 0)
    return {};
#else
  if (!gmtime_r(&value, &utc))
    return {};
#endif
  return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                     utc.tm_hour, utc.tm_min, utc.tm_sec);
}

PresetCommandParseResult ParsePresetCommand(const json& command, const std::string& player_id, int64_t now)
{
  PresetCommandParseResult result;
  const auto               malformed = [&result](const char* detail) {
    result.status = PresetCommandParse::kMalformed;
    result.detail = detail;
    return result;
  };

  if (!command.is_object())
    return malformed("command is not an object");
  if (const auto* id = StringField(command, "command_id"))
    result.command.command_id = *id;

  const auto* kind = StringField(command, "kind");
  if (!kind || *kind != "officer_preset_write")
    return malformed("kind is not officer_preset_write");
  if (result.command.command_id.empty())
    return malformed("command_id is missing");

  const auto* player = StringField(command, "player_id");
  if (!player || player->empty())
    return malformed("player_id is missing");
  result.command.player_id = *player;
  if (result.command.player_id != player_id) {
    result.status = PresetCommandParse::kForeignPlayer;
    result.detail = "command is for another player";
    return result;
  }

  const auto* expires = StringField(command, "expires_at");
  if (!expires)
    return malformed("expires_at is missing");
  const auto expires_at = ParseIso8601Utc(*expires);
  if (!expires_at)
    return malformed("expires_at does not parse");
  result.command.expires_at = *expires_at;

  const auto payload = command.find("payload");
  if (payload == command.end() || !payload->is_object())
    return malformed("payload is missing");
  const auto slot_field = payload->find("slot_id");
  if (slot_field == payload->end())
    return malformed("payload.slot_id is missing");
  const auto slot_id = DecimalInt64(*slot_field);
  if (!slot_id)
    return malformed("payload.slot_id is not a decimal string");
  auto content = Content(*payload);
  if (!content)
    return malformed("payload content is malformed");
  result.command.slot_id = *slot_id;
  result.command.content = std::move(*content);

  // Some JSON producers spell an absent optional object as null. That carries no precondition either way, so it
  // is accepted as absent; any other non-object is malformed because the executor cannot know what to compare.
  if (const auto precondition = command.find("precondition");
      precondition != command.end() && !precondition->is_null()) {
    if (!precondition->is_object())
      return malformed("precondition is malformed");
    const auto expected = precondition->find("expected");
    if (expected == precondition->end() || !expected->is_object())
      return malformed("precondition.expected is missing");
    auto expected_content = Content(*expected);
    if (!expected_content)
      return malformed("precondition.expected is malformed");
    result.command.precondition = std::move(*expected_content);
  }

  if (result.command.expires_at <= now) {
    result.status = PresetCommandParse::kExpired;
    result.detail = "command expired before execution";
    return result;
  }
  result.status = PresetCommandParse::kValid;
  result.detail.clear();
  return result;
}
} // namespace data_sync
