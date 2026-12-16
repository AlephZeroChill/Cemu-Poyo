# Cemu-Poyo — BrawlOnline.net Client Integration Guide

**Cemu-Poyo** implements **BrawlOnline.net's** whole-machine rollback ("Other Games" / `--mods-room`), `<User>/Online/` launcher handoff, ENet `mm` room client, 2–4 player GekkoNet + `'S'` v1 subframe input suggestions, decoupled Vulkan presentation, Smash 4 fast-boot/competitive defaults, and the v1 JSON-over-TCP automation harness (`--harness-port`).

---

## 1. Vendored Pinned Dependencies (`dependencies/brawlonline/`)

Wire-compatible libraries from `brawlonline.net` are vendored and pinned in [`dependencies/brawlonline/PINNED.json`](../dependencies/brawlonline/PINNED.json):

| Component | Upstream (`brawlonline.net`) | Local Path |
|---|---|---|
| **ENet + BrawlOnline IPv6** (`ENET_BRAWL_IPV6=1`) | `dolphin/Externals/enet` | `dependencies/brawlonline/enet` |
| **picojson** | `dolphin/Externals/picojson` | `dependencies/brawlonline/picojson` |
| **GekkoNet** (bit-identical `GekkoLib`) | `dolphin/Source/Core/Core/Brawlback/include/gekkonet/GekkoLib` | `dependencies/gekkonet/GekkoLib` |

To sync from a local `brawlonline.net` checkout:
```bash
./dependencies/brawlonline/sync_from_brawlonline.sh /path/to/brawlonline.net
```

---

## 2. Canonical Build for Distribution

Build a release binary with Vulkan, `libusb` (WUP-028 GameCube adapter), and portable mode enabled (see [README.md](../README.md) for Windows and macOS equivalents):

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=release \
  -DCMAKE_C_COMPILER=/usr/bin/clang \
  -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
  -DENABLE_VCPKG=ON \
  -DENABLE_VULKAN=ON \
  -DENABLE_LIBUSB=ON \
  -DALLOW_PORTABLE=ON

cmake --build build --target CemuBin -j"$(nproc)"
```

Output executable: `bin/Cemu_release` (Linux/macOS) or `bin/Cemu_release.exe` (Windows).

---

## 3. Launching Cemu from BrawlOnline Launcher

Parallel to `launcher/src/dolphin/mods/mods_args.ts` (`buildModsDolphinArgs()`):

```bash
Cemu_release \
  -g "/path/to/Super Smash Bros. for Wii U (USA).wua" \
  -m "/path/to/canonical/mlc01" \
  --user-dir "/path/to/BrawlOnline/User" \
  --boot-to-css \
  --mods-room '{"host":true,"build":{"hash":"<64 lowercase hex>","name":"Smash 4 Wii U v1.1.7"},"public":true,"controller":"gc","delay":2}' \
  --log-file "/path/to/BrawlOnline/User/Logs/cemu.log"
```

### Supported CLI Flags

| Flag | Env Fallback | Purpose |
|---|---|---|
| `-g, --game <path>` | — | Wii U title (`.wua`, `.rpx`, `.wud`, `.wux`) to boot |
| `-m, --mlc <dir>` | — | Canonical/sandboxed Wii U `mlc01` directory |
| `--user-dir <dir>` | `CEMU_BRAWLONLINE_USER_DIR` | BrawlOnline `<User>` dir containing `Online/{user.json, mods-request.json, mods-room.json, input-delay.json}` |
| `--online-dir <dir>` | `CEMU_BRAWLONLINE_ONLINE_DIR` | Direct path to the `Online/` directory (overrides `--user-dir/Online`) |
| `--mods-room <json>` | `PPR_MODS_ROOM` | Exact BrawlOnline `ModsRoomArg` JSON (`host: true` or `join: "CODE"`, `build`, `public`, `controller`, optional `delay`, `port`, `pad`, `rtc`, `start_boot_frame`) |
| `--machine-session <json>` | `PPR_MACHINE_SESSION` | Direct 2–4P whole-machine session JSON (`slot`, `port`, `delay`, `peers[{slot, host, port}]`, `controller`, `rtc`, `start_boot_frame`) |
| `--harness-port <port>` | `PPR_HARNESS_PORT` | Start BrawlOnline v1 JSON-over-TCP harness on `127.0.0.1:<port>` (auto-mutes audio unless `PPR_HARNESS_AUDIO=1`) |
| `--mm-host <host>` | `CEMU_MM_HOST` | Override `mm.brawlonline.net` |
| `--mm-port <port>` | `CEMU_MM_PORT` | Override `43113` |
| `--use-dev-server` | — | Point `mm` to `127.0.0.1:43113` |
| `--input-delay <0..9>` | `CEMU_NET_DELAY` | Override local GekkoNet input delay |
| `--resim-opt <0\|1\|2>` | `CEMU_ROLLBACK_GAME_OPT` | **`1` (recommended default)** enables 16 render skip hooks and stall-safe `SKIP_DSP` on Smash 4 USA v1.1.7. Scene rendering and flushing still run during replay to maintain draw queues. `0` disables the optimization and uses full-RAM GekkoNet checksums. `2` also skips effects and camera updates during replay, which can cause transient visual differences. |
| `--rollback-netplay` | `CEMU_ROLLBACK=1` | Arm deterministic rollback + Poyo JIT + single-core scheduler |
| `--boot-to-css` | `CEMU_SMASH4_BOOT_CSS=1` | Gecko-style RPX boot patch for Smash 4 USA v1.1.7 (`c80dd694`) skipping intro movie, title screen, and main menus straight to 4-player Smash CSS (auto-enables `--competitive-rules` unless `--competitive-rules=false`) |
| `--competitive-rules` | `CEMU_SMASH4_COMPETITIVE_RULES=1` | Default Smash 4 USA v1.1.7 match rules to standard competitive singles (`2 Stock`, `6:00` time limit, Items `None`/all `Off`, Pause `Off`, Team Attack `On`, Custom Fighters `Off`, Launch Rate `1.0x`, Damage Display `On`, SD Penalty `-1`) |
| `--mute-audio` | — | Mute host audio output (keeps guest DSP deterministic) |
| `--log-file <path>` | — | Redirect Cemu log output for launcher "Download logs" |

### Automatic Determinism & Handshake Guarantees

When `--mods-room`, `--machine-session`, or `--rollback-netplay` is passed, Cemu **automatically** pins:
- **Poyo deterministic JIT** (`PoyoBridge`)
- **Single-core deterministic scheduler** (`OSSchedulerBegin` forced to 1 thread)
- **Synchronized console RTC** (`rtc`, default `2026-01-01 00:00:00 UTC`)
- **Decoupled Vulkan presentation** (3-slot offscreen ring + async Present thread, avoiding VBlank back-pressure during rollbacks)
- **Strict `'H'` v2 peer handshake** verifying:
  - `titleId`, `rpxHashBase`, `rpxHashUpdated`
  - `optLevel` (`--resim-opt`)
  - `reserved` patch bitmask (`bit 0 = boot-to-css`, `bit 1 = competitive-rules`)
  - `S0` RAM and guest-thread hashes before syncing GekkoNet

All peers must reach the start boundary with matching game state. A mismatch aborts startup and reports the local and remote hashes. The handshake, GekkoNet sync, and first input share a 30-second deadline. GameCube sessions wait for confirmed frame-0 input before advancing. Peer loss during startup fails the attempt, and leaving or quitting cancels it. To retry a direct session, request `netplay_start` again on each peer after cleanup. If their game states have diverged, restart from the same boot state before retrying.

`build.hash` (reported in harness `status` and sent to `mm`) is computed deterministically as:
```text
SHA256("cemu-wiiu-v1:{titleId:016x}:{baseRpx:08x}:{updRpx:08x}:opt={opt}:css={css}:rules={rules}")
```

### Smash 4 Wii U Content & Save Requirements (Base + Update + DLC)

For a consistent experience across all players (and matching `build.hash` / `'H'` v2 handshakes), every player **must** supply all three Smash 4 Wii U components for the same region:
1. **Base game** — USA `00050000-10144F00` (base RPX `df40dcd0`)
2. **Latest update (v304 / v1.1.7)** — USA `0005000E-10144F00` (updated RPX `c80dd694`), required for balance patches, DLC fighter/stage compatibility, the `RollbackGameOpt` hooks (`--resim-opt 1` recommended), and `--boot-to-css` / `--competitive-rules`
3. **DLC package** — USA `0005000C-10144F00`, required so DLC fighters, stages, and CSS layouts match identically across peers

The launcher should also provision a consistent **canonical save** inside `-m <mlc01>` (100% fighters/stages unlocked, one-time DLC unlock popups already dismissed) so all peers boot into identical menus and CSS states. Cemu natively mounts NUS update/DLC directories without decryption once placed in `<GamePaths>` or installed under `mlc01/usr/title/`.

---

## 4. `<User>/Online/` File Handoff

Matches `launcher/src/dolphin/mods/room_files.ts` and `Online/User.cpp` verbatim:

- **`user.json`** (launcher → Cemu, polled every 500 ms): `{uid, playKey, displayName, connectCode, latestVersion}` (`playKey` is never logged or exposed in status JSON).
- **`mods-request.json`** (launcher → Cemu, polled every 250 ms & deleted on read): `{version: 1, id, op: "leave"|"kick"|"slot"|"public"|"controller"|"configure", ...}`.
- **`mods-room.json`** (Cemu → launcher, atomic `.tmp` rename on change & ≤ 5 s heartbeat): `{version: 1, kind, state, error, room, session, input, lastRequest, pid, updatedAt}`.
- **`input-delay.json`** (launcher → Cemu, deleted on read): `{version: 1, id, delay: 0..9}` — applies live via `gekko_set_local_delay()`.

---

## 5. Automation Harness (`--harness-port`)

Newline-delimited JSON over `127.0.0.1:<port>` (compatible with `brawlonline.net/harness/ppharness/`).

- **Request format:** `{"id": 1, "cmd": "<name>", "args": { ... }}\n`
- **Reply format:** `{"id": 1, "ok": true, "result": { ... }}\n` (or `{"id": 1, "ok": false, "error": "..."}\n`)

### Commands

- **Core:** `ping`, `status`, `wait_frame`, `pause`, `resume`, `frame_advance`, `screenshot`, `log_mark`, `stop_game`, `quit`
- **Memory:** `read_mem` (`{addr, len}` → base64 `data`), `write_mem` (`{addr, data}` CoW-safe), `read_u32`, `hash_mem` (SHA-256)
- **Inputs (ports 0–3, GC or VPAD):** `pad_set`, `pad_clear`, `pad_script` (`steps: [{start, end, buttons, stick_x, stick_y, ...}]`), `pad_script_status`
- **Online & Netplay:** `online_status`, `mods_status`, `mods_request`, `netplay_host`, `netplay_join`, `netplay_start`, `netplay_status`, `netplay_leave`, `machine_status`, `rollback_timings`

### Headless CI / Automated Testing Recipe (Linux)

```bash
CEMU_GC_ADAPTER=0 CEMU_PRESENT_HEADLESS=1 \
gamescope --backend headless -W 1280 -H 720 -- \
  ./bin/Cemu_release \
  -g "/path/to/Super Smash Bros. for Wii U (USA).wua" \
  -m "/path/to/canonical/mlc01" \
  --rollback-netplay --boot-to-css --harness-port 27500
```

`CEMU_PRESENT_HEADLESS=1` keeps the Vulkan offscreen ring active for `screenshot` captures while skipping WSI swapchain presents.

---

## 6. Release-Readiness Checklist for BrawlOnline Rollout

| Area | Status | Notes |
|---|---|---|
| Core rollback determinism (Smash 4, Pokkén, TTT2) | Verified (Linux x86_64) | 0 desyncs / 100% bit-exact across 7,200+ frames & 700+ chained rollbacks |
| Smash 4 v1.1.7 + DLC fast-boot & competitive rules | Verified (Linux x86_64) | 2-instance loopback netplay (`503/503` frames, `0` desyncs), all rules visually verified |
| `<User>/Online/` handoff & `--harness-port` | Verified (Linux x86_64) | File handoff + loopback 2P sessions verified |
| Smash 4 USA v1.1.7 two-peer loopback | Verified locally (Windows x64) | `clang-cl` Release build (source tree at `d827a263`) passed all 13 [loopback cases](../tests/windows_loopback/README.md) (9 startup, 4 gameplay) and the guest-memory CTest. Full-checksum runs reported `0` desyncs at 0 ms and 40 ms of simulated latency. |
| macOS (x64 / ARM64) builds | Pending | Build & smoke test on both architectures |
| Cross-OS rollback determinism | Pending | Determinism checks across `Linux ↔ Windows ↔ macOS` |
| Live `mm.brawlonline.net` WAN matchmaking | Pending | Live matchmaking + two-network NAT hole-punching |
| 3–4P sessions | Pending | Full human set playtest (Results → Rematch) |
| Cold Vulkan shader cache policy | Pending launcher decision | Recommend async pipeline compilation or shipping a pre-warmed Smash 4 pipeline cache |
