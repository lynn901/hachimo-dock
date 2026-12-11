# HachimoDock for ESP-Mosaico

An AMOLED warm-dark AI Agent desktop companion & widget dock for ESP-Mosaico (`esp32s31`), inspired by `ai-maker-lab/HachimoDock`.

## Features

- **Pet & AI Agent Stage (`PET`)**: Animated Westie puppy reacting to up to 3 agent slots (`AGY`, `WorkBuddy`, `AGENT 3`) across 7 states (`idle`, `thinking`, `working`, `waiting`, `done`, `error`, `sleep`), with task bubbles and tap-to-pet reaction.
- **Interactive Tool Approval Modal**: Host can request tool authorization (`ALLOW` / `DENY`) via touchscreen, AI button, or InteractionBoard keys.
- **Pomodoro Focus (`FOCUS`)**: 25m focus / 5m break timer with ring progress and haptic alerts.
- **Wooden Fish (`MUYU`)**: Tap or toggle auto-tap to accumulate merit with bounce animation and haptic feedback.
- **PC Monitor (`PC`)**: Live CPU, Memory, Battery, Hostname, and clock telemetry pushed from macOS/Linux over ESP-Iris RPC.
- **Answer Book (`ASK`)**: 24 curated oracle answers with shuffle animation.
- **InteractionBoard & Haptics**: 6 WS2812 RGB LEDs mirror the active Agent mood (breathe, chase, pulse, solid) and physical/touch Left/Right buttons switch pages or slots.

## Hardware Controls

- **Touchscreen**: Tap bottom dock (`PET`, `FOCUS`, `MUYU`, `PC`, `ASK`), tap pet stage, switch agent pills, control widgets, or tap `ALLOW` / `DENY` on approval modals.
- **AI Button**:
  - Single click: primary page action (pet / focus toggle / knock muyu / draw answer), or **ALLOW** when approval modal is active.
  - Double click: cycle agent slot, or **DENY** when approval modal is active.
  - Long press: switch to next page.
- **InteractionBoard (optional, auto-detected)**:
  - Left button: next page (or **ALLOW** on modal).
  - Right button: cycle agent slot on `PET` page / page action elsewhere (or **DENY** on modal).

## Build, Simulate & Deploy

From the workspace root (with ESP-IDF environment sourced):

```sh
# 1. PC simulator validation (runs portable C controller + GSP scene)
python mosaico.py project sim --project projects/hachimo_dock --interactive

# 2. Low-noise firmware build
python submodule/esp-mosaico-utils/mosaico-tools/skills/idf-low-noise-build/scripts/idf_low_noise_build.py --project projects/hachimo_dock build

# 3. Deploy to ESP-Mosaico over ESP-Iris USB
python mosaico.py iris system-update --project projects/hachimo_dock
```

## Host Bridge (`ESP-Iris RPC 0x4844`)

`tools/hachimo_bridge.py` communicates cleanly through `mosaico.py iris rpc` without competing for the USB port:

```sh
# Push live Agent status
python projects/hachimo_dock/tools/hachimo_bridge.py agent --slot 0 --name AGY --state working --bubble "Refactoring UI..."

# Push real macOS CPU / Memory / Battery telemetry once
python projects/hachimo_dock/tools/hachimo_bridge.py stats

# Pop an interactive approval request and wait for user decision on the device
python projects/hachimo_dock/tools/hachimo_bridge.py approval --id req-1 --agent AGY --tool bash --reason "Run unit tests?" --wait

# Run a local HTTP hook server (http://127.0.0.1:18484) + automatic stats sync
python projects/hachimo_dock/tools/hachimo_bridge.py serve
```

### AGY / WorkBuddy Integration & Auto-Start Bridge

`tools/hachimo_hook.py` forwards AGY (`~/.gemini/config/hooks.json`) and WorkBuddy
(`~/.workbuddy/settings.json`) lifecycle events to `http://127.0.0.1:18484/agent`.

`serve` uses a non-blocking coalescing queue so hook calls return in milliseconds,
and exposes `GET /health` alongside `GET /state`. A macOS LaunchAgent
(`~/Library/LaunchAgents/com.hachimo.dock.bridge.plist`) keeps the bridge running:

```sh
# Check bridge health
curl -s http://127.0.0.1:18484/health

# Manual HTTP push test
curl -s -X POST http://127.0.0.1:18484/agent \
  -H 'Content-Type: application/json' \
  -d '{"slot":0,"name":"AGY","state":"thinking","bubble":"Reading repository files..."}'
```
