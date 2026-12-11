# AGENTS.md

This file provides guidance to AI coding agents working with code in this repository.

## Project Overview

Community mod for Star Trek Fleet Command (STFC) — a desktop game that runs via Unity/IL2CPP. The mod hooks into the game's IL2CPP runtime to add QoL features (UI scaling, zoom controls, hotkeys, chat improvements, cargo viewers, data sync, etc.). Supports Windows (DLL proxy injection) and macOS (dylib injection).

## Build System

This project uses **XMake** (not CMake). All build configuration is in `xmake.lua` files. Language standard is C++23 with multi-threaded static runtime (`/MT`).

### Build Commands

```bash
# Configure and build (command line)
xmake                              # Build default target
xmake f -p macosx -a arm64 -m debug --target_minver=14.6   # Configure for macOS ARM debug
xmake f -p windows -m release         # Configure for Windows release

# Generate Visual Studio solution
xmake project -k vsxmake -m "debug,release"

# Clean
xmake clean -a

# macOS dev script (build, run, debug, crashlogs)
scripts/mac-build-test-debug.sh [build|run|debug|crashlogs] [-m debug|release|releasedbg]
```

### Build Modes
- `debug` — development
- `release` — production
- `releasedbg` — release with debug info, enables `_MODDBG` define

### Reset Build
Delete the `build/` folder to reset. Also delete `.vs/` for a full Visual Studio reset.

## Repository Expectations

- Keep changes scoped. Do not stage unrelated dirty files or generated artifacts unless the user explicitly asks.
- Before finishing C++ or patch work, run `git diff --check` and the narrowest relevant xmake build.
- For macOS core mod changes, use `xmake f -p macosx -a arm64 -m debug --target_minver=14.6 -y && xmake -y mods`.
- Review the final diff for risky hooks, platform guards, config default mismatches, and missing example config updates.
- If a subtree such as `macos-launcher/` needs specialized guidance, prefer a nested `AGENTS.md` near that code instead of overloading this root file.

## Architecture

### Build Targets (xmake.lua files)

| Target | Type | Platform | Description |
|---|---|---|---|
| `mods` | static lib | all | Core mod logic — patches, config, IL2CPP bindings |
| `stfc-community-mod` (win-proxy-dll) | shared DLL | Windows | Proxy DLL (`version.dll`) that loads into the game process |
| `stfc-community-mod` (macos-dylib) | shared dylib | macOS | Injected dylib equivalent |
| `stfc-community-mod-loader` | binary | macOS | Loader that injects the dylib into the game |
| `macOSLauncher` | Xcode app | macOS | Swift GUI launcher app |

### Source Layout

- **`mods/src/`** — Core mod code (the main codebase)
  - `config.h/.cc` — Singleton `Config` class, loads TOML settings, controls which patches are enabled
  - `patches/patches.cc` — Entry point: hooks `il2cpp_init`, then conditionally installs each patch
  - `patches/parts/` — Individual patch implementations (zoom, hotkeys, chat, UI scale, sync, etc.)
  - `patches/key.h`, `mapkey.h`, `modifierkey.h` — Keyboard input mapping system
  - `prime/` — Header-only IL2CPP type definitions mirroring the game's C# classes
  - `prime/proto/` — Protobuf definitions for game data sync
  - `il2cpp/` — IL2CPP helper functions for resolving methods, classes, and icalls at runtime
- **`win-proxy-dll/src/`** — Windows DLL proxy entry point
- **`macos-dylib/src/`** — macOS dylib entry point
- **`macos-loader/src/`** — macOS loader (finds game, injects dylib)
- **`macos-launcher/`** — Swift macOS GUI app
- **`third_party/libil2cpp/`** — IL2CPP SDK headers
- **`xmake-packages/`** — Custom xmake package definitions (e.g., `spud`)

### Key Patterns

**Hooking pattern** — All game function hooks use `spud` (function detour library) via `SPUD_STATIC_DETOUR`. Each hook function takes `auto original` as the first parameter to call through to the original:
```cpp
void SomeFunction_Hook(auto original, SomeClass* _this, ...) {
    // custom logic
    original(_this, ...);
}
```
macOS does not tolerate repeated hooks of the same function. If multiple features need to intercept the same game method, consolidate the behavior behind one detour or add platform guards instead of installing overlapping hooks.
Do not over-focus on hidden IL2CPP `MethodInfo*` parameters during drift repair; match the game-visible signature from `dump.cs` unless there is concrete runtime evidence that the hidden parameter is the issue.
Before adding a detour to a small IL2CPP wrapper or thunk, verify its native method extent against SPUD's architecture-specific overwrite size on every supported architecture for the exact client build. A successful platform build does not validate hook fit; prefer a substantive downstream method when exact per-architecture extent is unavailable.

**IL2CPP class resolution** — Game classes are resolved at runtime using helpers:
```cpp
static auto class_helper = il2cpp_get_class_helper("Assembly.Name", "Namespace", "ClassName");
static auto method = class_helper.GetMethodInfo("MethodName");
```

**Adding a new patch** — Create a `.cc` file in `mods/src/patches/parts/`, write an `InstallXxxHooks()` function, declare it in `patches.cc`, add a `bool installXxx` to `Config`, and register it in the `patches[]` array in `patches.cc`. Hook-install toggles are read from the `[patches]` TOML table in all build modes and should default to `true`; they exist as emergency compatibility switches for hook collisions or client drift.

**Separate hook installation from feature enablement** — Do not use a user-facing feature setting to decide whether its hooks are installed. Normally install all supported hooks, then have each hook check the feature setting and immediately preserve native behavior (usually by calling `original`) when the feature is disabled. Keep hook-install switches under `[patches]` and feature settings in their relevant sections such as `[ui]`, `[graphics]`, or `[audio]`; never place a feature-only toggle under `[patches]`. If an installer contains an early return based on a feature setting, or a `patches[]` entry points directly at a feature setting, treat that as a design error. Helpers that install no hooks, such as shortcut-only behavior, do not belong in `patches[]` at all.

**Config** — User settings are in TOML files. The `Config` singleton (`Config::Get()`) is loaded once during `il2cpp_init_hook`. Add new settings to `config.h`, add defaults in `defaultconfig.h`, and load them in `config.cc`. For user-facing settings, update only the English example (`example_community_patch_settings_en.toml`). Do not update the other localized examples unless the user explicitly asks for translation updates. The unsuffixed `example_community_patch_settings.toml` is only a pointer to these localized examples and should not be changed when adding or modifying settings.

### Dependencies (via xmake packages)

- `spud` — Function hooking/detour library
- `eastl` — EA's STL replacement
- `spdlog` — Logging
- `toml++` — TOML config parsing
- `nlohmann_json` — JSON handling
- `cpr` / `libcurl` — HTTP requests (for data sync)
- `protobuf` — Protocol buffers (game data)
- `simdutf` — UTF encoding
- `libil2cpp` — Local package pointing to `third_party/libil2cpp`

## Code Style

- Uses `.clang-format` — 2-space indent, 120 column limit, Linux brace style, aligned assignments/declarations
- Version is defined in `mods/src/version.h` (VERSION_MAJOR/MINOR/REVISION/PATCH)
- Prefer narrow platform guards such as `#if _WIN32`, `#if !_WIN32`, and `#if __APPLE__`; do not assume every non-Windows path is macOS.
- Logging via `spdlog::info()`, `spdlog::debug()`, etc.

## Branches

- `main` — stable releases
- `dev` — active development (PR target)

## CDB community builds (signed, custom loading screen)

When the user provides a new loading screen image and asks for a new cdb build, produce a signed zip exactly like the previous `cdb-community-mod-<version>.zip` artifacts in `build/windows/x64/release/`. Build in the main checkout (`C:\Users\Danny\Desktop\dev\stfc-mod`), no separate worktree needed.

### Steps

1. **Embed the image**: overwrite `assets/loadingscreen.png` with the new image, then **delete `mods/src/patches/parts/embedded_loading_image.h`**. This deletion is mandatory — the xmake `before_build` embed step skips regeneration when the header's mtime is newer than the png's, and the repo tracks a stale committed header, so skipping this silently ships the old image.

2. **Build** — you MUST pass `-p windows`. Without it xmake autodetects the mingw platform (Git's mingw64 install shadows MSVC detection) and fails with `cannot get program for cc/cxx`:
   ```
   xmake f -p windows -m release -y
   xmake -y
   ```
   The repo pins xmake 3.1.1. A portable copy lives at `C:\Users\Danny\AppData\Local\Temp\xmake311\xmake311extracted\xmake\xmake.exe` — but it is in Temp and may be cleaned up; re-download the xmake 3.1.1 win64 zip from GitHub if missing. Output: `build/windows/x64/release/stfc-community-mod.dll`.

3. **Verify embedding** before signing: search the DLL bytes for a chunk of the new png (e.g. bytes 5000-5100). If absent, the header was stale — go back to step 1.

4. **Sign** with Azure Artifact Signing (same public-trust signature as CI):
   - Copy the DLL to `version.dll`
   - Signing assets are in `.localassets/signing/`: `tsclient/bin/x64/` holds the trusted-signing client (dlib + dependencies), `metadata.json` holds endpoint/account/profile plus `ExcludeCredentialTypes` so auth falls through to the Azure CLI login (already signed in on this machine with the signer role)
   - Run signtool from the directory containing the dlib (it resolves dependencies relative to it):
     ```
     "C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\signtool.exe" sign /fd SHA256 /tr http://timestamp.acs.microsoft.com /td SHA256 /dlib Azure.CodeSigning.Dlib.dll /dmdf metadata.json <path>\version.dll
     ```
   - If the nuget client is ever missing, re-extract `bin/x64/*` flat (all DLLs in one directory) from `Microsoft.Trusted.Signing.Client` — a recent stable version, not the newest.

5. **Verify the signature**: `signtool verify /pa version.dll` must succeed.

6. **Package**: zip containing only `version.dll`, named `cdb-community-mod-<VERSION_MAJOR>.<VERSION_MINOR>.<VERSION_REVISION>.<VERSION_PATCH>.zip` (from `mods/src/version.h`), placed in `build/windows/x64/release/` alongside the previous versions.
