# Officer preset commands

<p align="center">
  <img src="https://repository-images.githubusercontent.com/693298224/6a87716f-3dbb-48a5-80e0-709e0a1ad133" alt="STFC Community Mod">
</p>

Officer preset commands let a sync endpoint write your officer presets into the game
while you play. A website or tool that implements the contract can fill, rename, or
reorder a preset slot in your running client and learn within seconds whether the
write took effect.

This is remote control of game state by design. Only enable it for endpoints you
trust.

## Enable it for a sync target

Commands are off everywhere unless you opt in per target:

```toml
[sync.targets.stfcpro]
url = "https://sync.example.com/"
token = "<your token>"
commands = true
```

Targets inherit `[sync]`-level keys, so `commands = true` in `[sync]` enables the
channel for every target that does not override it. Heartbeats and command execution
follow the same rule: no target with `commands` enabled, no remote writes.

While you are logged in, each enabled target receives a heartbeat about every ten
seconds. Heartbeats ride the same URL, token, proxy, and TLS configuration as batch
uploads, on their own threads, so a large upload never delays command pickup.

## What an endpoint can and cannot do

A write names one preset slot and the exact content it should hold: name, order, and
the officer ids by seat. The mod executes writes one at a time, in the order they
arrive, through the same save call the game's own preset screen uses.

Every write is checked before and after:

- Commands for a different player are dropped silently. Commands past their
  `expires_at`, malformed commands, and duplicates are never executed.
- A command can carry a precondition: the content the slot is expected to hold first.
  If the slot holds anything else, the write is refused and reported instead of
  overwriting a change the endpoint did not know about.
- After the save call, the mod watches the game state the server pushes back. The
  write only counts as completed when the slot converges to exactly the written
  content.

Outcomes travel back through ordinary sync as `command_report` records:
`completed`, `failed`, `precondition_failed`, `expired`, or `malformed`, with a short
detail string. There is no configuration that enables commands but silences their
outcomes; reports share the `commands` opt-in.

Execution never blocks the game thread. Network threads never touch game state.

## The trust decision is yours

The endpoint you enable can rewrite your officer presets at any time while you play.
It cannot read your token, and commands cannot reach beyond preset slots — there is
no other command kind — but a hostile or buggy endpoint can still cost you crew
arrangements you care about.

The mod validates structure, not intent. Prefer endpoints that show you what they
will write before they write it, and keep `commands` off for targets that exist only
to receive your data.

## Contract for endpoint operators

The channel is symmetric: the same heartbeats that prove presence downstream carry
commands upstream. Any service can implement it.

### Heartbeat (mod → endpoint)

POSTed like a batch upload, as a JSON object rather than an array, to the target URL
with the same authentication:

```json
{
  "type": "heartbeat",
  "player": "<canonical player id>",
  "mod_version": "2.0.1.2",
  "game_version": "1.000.53831",
  "instance_id": "<uuid, stable per game process>",
  "executor": { "busy": false, "queue_depth": 0 }
}
```

`executor` is telemetry: whether a write is being verified and how many wait behind
it. Endpoints can use it to pace dispatch.

### Commands (endpoint → mod, in the heartbeat response)

The response body is `{}` when nothing is pending, or:

```json
{
  "commands": [
    {
      "command_id": "<uuid>",
      "kind": "officer_preset_write",
      "player_id": "<same player the heartbeat claimed>",
      "issued_at": "2027-01-01T22:00:00Z",
      "expires_at": "2027-01-01T22:10:00Z",
      "payload": {
        "slot_id": "2771273380538963448",
        "name": "Sphere",
        "order": 26,
        "officer_ids": ["1511887954", "0", "0", "0", "0", "0", "0", "0", "0", "0"]
      },
      "precondition": {
        "expected": {
          "name": "Old name",
          "order": 26,
          "officer_ids": ["1511887954", "0", "0", "0", "0", "0", "0", "0", "0", "0"]
        }
      }
    }
  ]
}
```

Int64 fields — `slot_id` and every `officer_ids` entry — are decimal strings, because
they exceed the safe integer range of JavaScript. The mod rejects JSON numbers in
their place rather than rounding through a double. `officer_ids` is the crew by seat,
zero-padded; the game writes exactly the list it is given. `precondition` is optional.

Delivery is at-least-once: an endpoint should resend non-terminal commands until the
mod reports an outcome. The mod deduplicates by `command_id`, so redelivery is safe.
Exactly-once execution is per game process; a process that exits after executing but
before reporting can execute a redelivered command again. Writes are idempotent in
content, so replay is harmless for presets — endpoints should still prefer short
expiry windows.

### Reports (mod → endpoint, inside ordinary sync batches)

```json
{
  "type": "command_report",
  "command_id": "<uuid>",
  "status": "completed",
  "detail": "write verified in synced slot state",
  "reported_at": "2027-01-01T22:00:07Z"
}
```

Reports are records like any other, stamped with the player id and subject to the
same retry and ordering rules. A report for a command the endpoint did not issue is
meaningless and should be discarded; a report whose player does not match the
command's player is forged by definition.

## Limitations

- Writes execute only while you are logged in, for the player you are logged in as.
- One write at a time per game process, spaced at least two seconds apart.
- Verification waits at most fifteen seconds for the server to converge. A write that
  times out is reported as failed even when it may have succeeded; endpoints that
  care should compare the slot's synced state before retrying.
- Writes through this channel are invisible in the game's UI until the interface
  refreshes its own copy — typically the next time the presets screen opens.
