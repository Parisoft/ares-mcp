<img src="https://github.com/ares-emulator/ares/blob/master/ares/ares/resource/logo@2x.png" width="350"/>

[![License: ISC](https://img.shields.io/badge/License-ISC-blue.svg)](https://github.com/higan-emu/ares/blob/master/LICENSE)

# ares-mcp

This repository is a fork of
[ares](https://github.com/ares-emulator/ares) — a multi-system emulator that
began development on October 14th, 2004, as a descendant of
[higan](https://github.com/higan-emu/higan) and
[bsnes](https://github.com/bsnes/bsnes/), focused on accuracy and preservation.

This fork adds a **headless multi-system core host** that speaks the
[Model Context Protocol (MCP)](https://modelcontextprotocol.io): an
`ares-mcp` server supporting **Nintendo 64 (`n64`)**, **Sega Mega Drive /
Genesis (`md`)**, and **Neo Geo Pocket Color (`ngpc`)** over JSON-RPC 2.0 on
stdio, with no GUI, no SDL, and no X server. AI agents (or any MCP client) can
load a ROM, advance emulation frame by frame, send controller input, capture
screenshots and audio, read the emulator log, and attach a GDB client (N64) —
useful for validating and debugging games in CI-style environments with no
display.

## What this fork adds

* __`ares-mcp`__ (`mcp/`) — the headless multi-system host, in two modes:
  * `ares-mcp mcp` — MCP server (JSON-RPC 2.0 over stdio) with ten `ares_*`
    tools (legacy `n64_*` tool names are accepted as backward-compatibility
    aliases)
  * `ares-mcp run` — plain headless CLI runner (ROM in; frames, screenshot,
    WAV, save states, GDB port out)
* __Build support__ — `cmake -DARES_BUILD_MCP=ON` builds the `n64`, `md`, and
  `ngp` cores plus the MCP server, skipping the GUI toolkit (hiro), the
  SDL-based output layer (ruby), the desktop application, and prebuilt binary
  dependencies.
* __Generic headless media layer__:
  * Pitch-aware video capture via `Platform::video`
  * Multi-stream audio mixing resampled to 48 kHz stereo via `Platform::audio`
  * System-aware controller input mapping for N64, Mega Drive, and NGPC
* __N64 core fixes required for headless use__:
  * CP0 `COUNT` reads (`mfc0`/`dmfc0 $9`) and the timer interrupt now account
    for clocks accumulated since the last synchronization
  * RDRAM hidden-bit shadow memory is allocated and null-guarded on the
    software path
  * All diagnostics are routed to stderr so stdout carries only the MCP
    protocol stream

Everything else is stock ares; the upstream GUI remains fully buildable.

## Supported systems

| ID | System | Extensions | Notes |
|---|---|---|---|
| `n64` | Nintendo 64 | `.z64`, `.n64`, `.v64` | Built-in PIF ROM (no external BIOS needed). Supports GDB remote debugging. |
| `md` | Sega Mega Drive / Genesis | `.md`, `.gen`, `.smd`, `.bin` | Built-in TMSS ROM (optional via `tmss` / `--tmss`). Defaults to 6-button Fighting Pad. |
| `ngpc` | Neo Geo Pocket Color | `.ngpc`, `.ngc` | Requires external BIOS via `bios` / `--bios` or `ARES_NGPC_BIOS` env var. |

## Building

Requirements: CMake ≥ 3.28, a C++20 compiler (GCC 12+ / Clang 15+), Ninja.

```sh
cmake -B build -G Ninja -DARES_BUILD_MCP=ON
ninja -C build mcp
```

The server binary is produced at `build/rundir/bin/ares-mcp`.

Notes:

* `-DARES_BUILD_MCP=ON` restricts the build to the `n64`, `md`, and `ngp` cores
  plus `mcp/` — nothing GUI-related is compiled, so no SDL/GTK/Qt or display
  is needed.
* Omit the option to build upstream ares (all cores + GUI) as usual.
* Video: Mega Drive and Neo Geo Pocket Color render entirely in software. On
  N64, the RDP uses ares' paraLLEl (Vulkan) backend; pass `--gpu` (MCP:
  `ares_load` `gpu: true`) where a Vulkan driver exists.

## Running

### As an MCP server

```sh
ares-mcp mcp [--verbose]
```

The server speaks JSON-RPC 2.0 on **stdout**; all log/diagnostic output goes
to **stderr** and never corrupts the protocol stream. Point any MCP client at
it:

```json
{
  "mcpServers": {
    "ares": {
      "command": "/path/to/ares-mcp",
      "args": ["mcp"]
    }
  }
}
```

For Neo Geo Pocket Color, either pass `bios` in `ares_load` or set
`ARES_NGPC_BIOS` in the server environment.

Typical agent workflow: `ares_load` a ROM (the console powers on), `ares_run`
to advance N frames, `ares_screenshot` to see the screen, `ares_input` to send
controller input, `ares_log`/`ares_status` to inspect what happened.

### Headless CLI

```
Usage:
  ares-mcp mcp [options]     Run as an MCP (Model Context Protocol) server
  ares-mcp run [options]     Run a ROM headless (CLI)

Options:
  --rom <path>              ROM to load (.z64/.n64/.v64, .md/.gen/.smd/.bin, .ngpc/.ngc)
  --system <auto|n64|md|ngpc>  System override (default: auto-detect from extension)
  --save-dir <dir>          Directory for save files (default: current directory)
  --region <auto|ntsc|ntsc-u|ntsc-j|pal>  Region override (default: from ROM header)
  --bios <path>             NGPC BIOS ROM path (or set ARES_NGPC_BIOS)
  --fast-boot               NGPC: skip the BIOS boot animation
  --tmss                    Mega Drive: enable the TMSS boot ROM check
  --controller <6-button|3-button>  Mega Drive controller type (default: 6-button)
  --expansion               N64: emulate the 8MB Expansion Pak
  --homebrew                N64: enable homebrew mode (emux extensions)
  --deterministic           N64: deterministic entropy (reproducible runs)
  --interpreter             N64: force the CPU/RSP interpreter (no recompiler)
  --gpu                     N64: enable Vulkan/paraLLEl RDP rendering (needs a GPU)
  --gdb-port <port>         N64: open the GDB remote debug server on 127.0.0.1:<port>
  --await-debugger          N64: hold execution until a GDB client connects
  --frames <n>              Stop after n frames (default: until interrupted)
  --screenshot <path>       Save the final frame as a PNG
  --wav <path>              Record audio to a WAV file
  --wav-seconds <n>         Audio capture length in seconds (default: whole run)
  --state-in <path>         Load a save state before running
  --state-out <path>        Save a state when the run ends
  --verbose                 Echo core log messages to stderr
```

Examples:

```sh
ares-mcp run --rom game.z64 --frames 1200 --screenshot n64.png --wav audio.wav
ares-mcp run --rom game.md --frames 300 --screenshot md.png
ares-mcp run --rom game.ngpc --bios ngpc-bios.rom --fast-boot --frames 300 --screenshot ngpc.png
```

## Tools

| Tool | Parameters | What it does |
|---|---|---|
| `ares_status` | — | Console state: `supported_systems`, ROM loaded (`system`, `name`, `region`), running/paused, frame count, GDB status |
| `ares_load` | `rom`, `system?`, `save_dir?`, `region?`, `bios?`, `fast_boot?`, `tmss?`, `controller_type?`, `expansion_pak?`, `homebrew?`, `recompiler?`, `deterministic?`, `gpu?` | Load a ROM and power on the console (replaces any loaded game) |
| `ares_run` | `frames?` (default 60, max 36000), `stop?` (default true) | Advance emulation N frames; blocks until done |
| `ares_input` | `port?`, `control`, `action?` (`press`/`release`/`tap`), `value?` (N64 axes, -100..100), `frames?` (tap hold, default 6) | Send controller input (see below) |
| `ares_screenshot` | `path?` | Capture the current video output as PNG (returned inline + saved to disk) |
| `ares_log` | `limit?` (default 100, max 1000), `filter?` | Read the emulator log: core messages, boot progress, exceptions |
| `ares_record` | `seconds?` (default 5, max 300), `path?` | Record stereo audio to a 48 kHz WAV file (core must be running — `ares_run` with `stop: false`) |
| `ares_pause` | — | Frame-accurate pause |
| `ares_resume` | — | Resume a paused core |
| `ares_stop` | — | Stop the core; the ROM stays loaded and `ares_run` resumes from the current frame |

Legacy `n64_*` tool names (e.g., `n64_load`, `n64_status`) are automatically
routed to their `ares_*` equivalents (`n64_load` defaults `system` to `"n64"`).

## Controller input (`ares_input`)

| System | Ports | Controls |
|---|---|---|
| Nintendo 64 | 1–4 | Buttons: `a`, `b`, `start`, `z`, `l`, `r`, `up`, `down`, `left`, `right`, `cam_up`, `cam_down`, `cam_left`, `cam_right`. Analog stick: `x`, `y` (`value` -100..100; `release` recenters). |
| Sega Mega Drive | 1–2 | `up`, `down`, `left`, `right`, `a`, `b`, `c`, `start`, plus `x`, `y`, `z`, `mode` (on the default `6-button` controller). |
| Neo Geo Pocket Color | 1 | `up`, `down`, `left`, `right`, `a`, `b`, `option`, `power`, `debugger`. |

Actions:

| Action | Behavior |
|---|---|
| `tap` (default) | Press, then auto-release after `frames` frames (default 6) — the usual way to flick a button |
| `press` | Hold until an explicit `release` |
| `release` | Unpress (or recenter an axis) |

Input is applied on the core thread at the moment the game polls its
controller, so a press is never lost across a frame boundary.

## Example session

```
ares_load       { "rom": "game.md" }
ares_run        { "frames": 120 }
ares_screenshot {}
ares_input      { "control": "start", "action": "tap" }
ares_run        { "frames": 30 }
ares_screenshot {}
ares_load       { "rom": "game.ngpc", "bios": "ngpc-bios.rom", "fast_boot": true }
ares_run        { "frames": 60 }
ares_screenshot {}
ares_status     {}
```

## Testing

```sh
python3 mcp/test/mcp_client.py
```

Generates temporary clean-room test ROMs (and a synthetic NGPC BIOS) and runs
the end-to-end suite against `build/rundir/bin/ares-mcp` covering all three
systems: protocol handshake, tool catalog, load/run, screenshot content and
dimension checks, controller input round-trips and error handling, log and
status behavior, legacy `n64_*` alias, and clean shutdown.

Single-system testing is also supported:

```sh
python3 mcp/test/mcp_client.py --system md --rom path/to/game.md --no-check
python3 mcp/test/mcp_client.py --system ngpc --rom path/to/game.ngpc --bios path/to/bios.rom --no-check
python3 mcp/test/mcp_client.py --system n64 --rom path/to/game.z64 --no-check
```

Test ROMs are not committed to this repository (see `.gitignore` for
provenance).

## Debugging (N64)

The N64 core includes a complete GDB Remote Serial Protocol server (software
breakpoints, read/write/access watchpoints, single step, registers, memory
access). In CLI mode:

```sh
ares-mcp run --rom game.z64 --gdb-port 20000 --await-debugger
```

then `target remote 127.0.0.1:20000` from GDB. `ares_status` reports the GDB
server state in MCP mode.

## Project layout

```
mcp/            the headless multi-system host (MCP server + CLI)
  server.cpp    MCP protocol server (tools, JSON-RPC 2.0 over stdio)
  core-host.cpp core lifecycle: load/power/run/stop, input, video, audio, states
  platform.hpp  ares Platform interface implementation (headless)
  test/         e2e test client + clean-room test-ROM generators
ares/n64/       Nintendo 64 core
ares/md/        Sega Mega Drive core
ares/ngp/       Neo Geo Pocket / Neo Geo Pocket Color core
ares/ares/      core framework
nall/           Near's alternative to the C++ standard library (GDB server, TCP, ...)
libco/          cooperative multithreading library
mia/            ROM database and loader
```

## Upstream

This fork tracks
[ares-emulator/ares](https://github.com/ares-emulator/ares). Official ares
releases are on [the ares website](https://ares-emu.net); upstream build
guides for the full multi-system build live in the
[ares wiki](https://github.com/ares-emulator/ares/wiki). Questions and chat:
[ares Discord](https://discord.com/invite/gz2quhk2kv).
