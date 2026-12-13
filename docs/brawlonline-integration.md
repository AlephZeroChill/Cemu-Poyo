# BrawlOnline.net Client Integration Guide

This fork of Cemu implements **BrawlOnline.net's** whole-machine rollback ("Other Games" / `--mods-room`), `<User>/Online/` launcher handoff, ENet `mm` room client, 2–4 player GekkoNet + `'S'` v1 subframe input suggestions, and v1 JSON-over-TCP automation harness (`--harness-port`).

---

## 1. Vendored Pinned Dependencies (`dependencies/brawlonline/`)

Exact wire-compatible libraries from `brawlonline.net` are vendored and pinned in [`dependencies/brawlonline/PINNED.json`](../dependencies/brawlonline/PINNED.json):

| Component | Upstream (`brawlonline.net`) | Local Path |
|---|---|---|
| **ENet + BrawlOnline IPv6** (`ENET_BRAWL_IPV6=1`) | `dolphin/Externals/enet` | `dependencies/brawlonline/enet` |
| **picojson** | `dolphin/Externals/picojson` | `dependencies/brawlonline/picojson` |
| **GekkoNet** (bit-identical `GekkoLib`) | `dolphin/Source/Core/Core/Brawlback/include/gekkonet/GekkoLib` | `dependencies/gekkonet/GekkoLib` |

To update from a local `brawlonline.net` checkout:
```bash
./dependencies/brawlonline/sync_from_brawlonline.sh /path/to/brawlonline.net
```

---

## 2. Launching Cemu from BrawlOnline Launcher

Parallel to `launcher/src/dolphin/mods/mods_args.ts` (`buildModsDolphinArgs()`):

```bash
Cemu \
  -g "/path/to/Super Smash Bros. for Wii U.wua" \
  -m "/path/to/mlc01" \
  --user-dir "/path/to/BrawlOnline/User" \
  --mods-room '{"host":true,"build":{"hash":"<64 lowercase hex>","name":"Smash 4 Wii U v1.1.7"},"public":true,"controller":"gc","delay":2}' \
  --log-file "/path/to/BrawlOnline/User/Logs/cemu.log"
```

### Supported CLI Flags

| Flag | Env Fallback | Purpose |
|---|---|---|
| `-g, --game <path>` | — | Wii U title (`.wua`, `.rpx`, `.wud`, `.wux`) to boot |
| `-m, --mlc <dir>` | — | Canonical/sandboxed Wii U `mlc01` directory |
| `--user-dir <dir>` | `CEMU_BRAWLONLINE_USER_DIR` | BrawlOnline `<User>` dir containing `Online/{user.json, mods-request.json, mods-room.json, input-delay.json}` |
| `--online-dir <dir>` | `CEMU_BRAWLONLINE_ONLINE_DIR` | Direct path to the `Online/` directory |
| `--mods-room <json>` | `PPR_MODS_ROOM` | Exact BrawlOnline `ModsRoomArg` JSON (`host: true` or `join: "CODE"`, `build`, `public`, `controller`, optional `delay`, `port`, `pad`, `rtc`, `start_boot_frame`) |
| `--machine-session <json>` | `PPR_MACHINE_SESSION` | Direct 2–4P whole-machine session JSON (`slot`, `port`, `delay`, `peers[{slot, host, port}]`, `controller`, `rtc`, `start_boot_frame`) |
| `--harness-port <port>` | `PPR_HARNESS_PORT` | Start BrawlOnline v1 JSON-over-TCP harness on `127.0.0.1:<port>` (auto-mutes audio unless `PPR_HARNESS_AUDIO=1`) |
| `--mm-host <host>` | `CEMU_MM_HOST` | Override `mm.brawlonline.net` |
| `--mm-port <port>` | `CEMU_MM_PORT` | Override `43113` |
| `--use-dev-server` | — | Point `mm` to `127.0.0.1:43113` |
| `--input-delay <0..9>` | `CEMU_NET_DELAY` | Override local GekkoNet input delay |
| `--resim-opt <0\|1\|2>` | `CEMU_ROLLBACK_GAME_OPT` | `0` = off (full-RAM GekkoNet checksums), `1` = pixel-exact default, `2` = aggressive `ResimHide` |
| `--rollback-netplay` | `CEMU_ROLLBACK=1` | Arm deterministic rollback + Poyo JIT + single-core scheduler |
| `--boot-to-css` | `CEMU_SMASH4_BOOT_CSS=1` | Gecko-style RPX patch for Smash 4 USA v1.1.7 (`c80dd694`) skipping intro movie, title screen, and main menus straight to 4-player Smash Character Select (automatically enables `--competitive-rules` unless disabled with `--competitive-rules=false`) |
| `--competitive-rules` | `CEMU_SMASH4_COMPETITIVE_RULES=1` | Default Smash 4 USA v1.1.7 match rules to standard competitive singles (`2 Stock`, `6:00` time limit, Items `Off` / all disabled, Pause `Off`, Custom Fighters `Off`, Team Attack `On`, Launch Rate `1.0x`, Damage Display `On`, SD Penalty `-1`; included in build hash & `'H'` v2 handshake) |
| `--mute-audio` | — | Mute host audio output (keeps guest DSP deterministic) |
| `--log-file <path>` | — | Redirect Cemu log output for launcher "Download logs" |

When `--mods-room`, `--machine-session`, or `--rollback-netplay` is passed, Cemu **automatically** pins:
- Poyo deterministic JIT (`PoyoBridge`)
- Single-core deterministic scheduler (`OSSchedulerBegin` forced to 1 thread)
- Synchronized console RTC (`rtc`, default `2026-01-01 00:00:00 UTC`)
- Content-hash + `optLevel` + `S0` pre-sync verification in `'H'` v2 peer handshake

### Smash 4 Wii U Content Requirements (Base + Update + DLC)

For a consistent experience across all players (and matching `build.hash` / `'H'` v2 handshakes), every player **must** supply all three Smash 4 Wii U components for the same region:
1. **Base game** (e.g. USA `00050000-10144F00`, base RPX `df40dcd0`)
2. **Latest update — v304 / v1.1.7** (USA `0005000E-10144F00`, updated RPX `c80dd694`) — required for all balance patches, DLC fighter/stage compatibility, and verified `RollbackGameOpt` Level 1/2 hooks
3. **DLC package** (USA `0005000C-10144F00`) — required so DLC fighters, stages, and CSS layouts match across peers

The launcher should also give every player a consistent canonical save inside `-m <mlc>` (with 100% characters/stages unlocked and one-time DLC unlock popups already dismissed) so all peers land on identical menus and CSS states from boot. Cemu mounts NUS update/DLC folders natively without decryption once placed in `<GamePaths>` (or installed in `mlc01/usr/title/`).

---

## 3. `<User>/Online/` File Handoff

Matches `launcher/src/dolphin/mods/room_files.ts` and `Online/User.cpp` verbatim:

- **`user.json`** (launcher → Cemu, polled every 500 ms): `{uid, playKey, displayName, connectCode, latestVersion}` (`playKey` is never logged or exposed in status JSON).
- **`mods-request.json`** (launcher → Cemu, polled every 250 ms & deleted on read): `{version: 1, id, op: "leave"|"kick"|"slot"|"public"|"controller"|"configure", ...}`.
- **`mods-room.json`** (Cemu → launcher, atomic `.tmp` rename on change & ≤ 5 s heartbeat): `{version: 1, kind, state, error, room, session, input, lastRequest, pid, updatedAt}`.
- **`input-delay.json`** (launcher → Cemu, deleted on read): `{version: 1, id, delay: 0..9}` — applies live via `gekko_set_local_delay()`.

---

## 4. Automation Harness (`--harness-port`)

Newline-delimited JSON over `127.0.0.1:<port>` (compatible with `brawlonline.net/harness/ppharness/`):

- **Core:** `ping`, `status`, `wait_frame`, `pause`, `resume`, `frame_advance`, `screenshot`, `log_mark`, `stop_game`, `quit`
- **Memory:** `read_mem` (base64), `write_mem` (CoW-safe), `read_u32`, `hash_mem` (SHA-256)
- **Inputs (ports 0–3, GC or VPAD):** `pad_set`, `pad_clear`, `pad_script`, `pad_script_status`
- **Online & Netplay:** `online_status`, `mods_status`, `mods_request`, `netplay_host`, `netplay_join`, `netplay_start`, `netplay_status`, `netplay_leave`, `machine_status`, `rollback_timings`
