# Cemu-Poyo

> [!WARNING]
> **Extremely Experimental Prototype:** Cemu-Poyo is an early, rapidly moving research fork. Expect rough edges, breaking CLI/protocol changes, unverified edge cases, and potential desyncs or crashes. Only **Linux x86_64** has been tested so far (Windows x64 and macOS x64/ARM64 ports are untested on real hardware, and live WAN netplay has not yet been battle-tested). Please do **not** report Cemu-Poyo issues to the upstream Cemu project.

**Cemu-Poyo** is an experimental fork of [Cemu](https://github.com/cemu-project/Cemu) exploring low-latency **whole-machine rollback netplay** and **BrawlOnline.net** integration, powered by the brand-new **Poyo** PowerPC JIT.

## What Makes Cemu-Poyo Different

- **Poyo Deterministic PowerPC JIT (`dependencies/poyo`):**
  - Replaces Cemu's recompiler with a very fast C++20 PowerPC 750CL/Espresso SSA-IR JIT supporting x86-64 and AArch64.
  - Background ahead-of-time precompilation + on-demand JIT compilation with strict W^X, and cross-architecture semantics.
- **Deterministic, Rollbackable Fibers (`src/util/Fiber/`):**
  - Stock Cemu executes guest CafeOS threads on host OS fibers whose stacks and control state live outside the emulator's rollback state.
  - Cemu-Poyo replaces this with **snapshot-capable user-space fibers**: each fiber runs on a tracked user-space stack with custom register/context switching so live fiber stacks, CPU contexts, and single-core CafeOS scheduling can be captured and rolled back deterministically.
- **Rewritten Vulkan Shader Compiler & Stateless GPL Pipeline (`src/Cafe/HW/Latte/SpirvTranslator/`, `VulkanGplCache`):**
  - **Direct Latte → Scalar SSA IR → SPIR-V 1.3 translator:** Translates Wii U Latte shader bytecode straight to SPIR-V 1.3 without GLSL generation or `glslang`, using an in-place vectorized stateless vertex attribute decode loop and uniform-driven draw state (half-Z, alpha test, streamout) so each guest shader compiles once instead of multiplying per draw state.
  - **Separate-stage `VK_EXT_graphics_pipeline_library` + `VK_KHR_dynamic_rendering`:** Compiles vertex and pixel stages independently with Extended Dynamic State 1/2 and fast-links them on the draw thread in microseconds.
  - **Bind/load-time background precompilation:** Hooks `GX2SetVertexShader` / `GX2SetPixelShader` (including display lists) onto a priority worker pool so shaders compile ahead of their first draw, cutting cold match-load compile time and avoiding mid-match stalls.
  - **Safe automatic fallback & overrides:** Auto-enabled on verified fast-linking GPL drivers (**Mesa RADV** and **NVIDIA proprietary**) with seamless fallback to the legacy Vulkan path on unsupported/non-allowlisted drivers, geometry shaders, rects, integer targets, or graphic-pack shader replacements. Override at runtime with `CEMU_VK_PIPELINE_LIBRARIES=0|1`, `CEMU_VK_SPIRV_TRANSLATOR=0`, or `CEMU_VK_DYNAMIC_RENDERING=0`.
  - **Differential verification harness (`tests/shader_harness/`, built with `-DCEMU_BUILD_TESTS=ON`):** Includes offline front-end/driver benchmarks (`shader_oldfe`, `shader_drvbench`) and a headless Vulkan GPU differential oracle (`shader_oracle`) that executes legacy GLSL SPIR-V and direct SPIR-V side-by-side on the GPU.
- **Decoupled Vulkan Presentation:**
  - Renders to a 3-slot offscreen Vulkan ring handed off to a dedicated Present thread so display VBlank pacing never stalls rollback catch-up frames.
- **BrawlOnline.net & GekkoNet Integration:**
  - 2–4 player **GekkoNet** rollback networking (`dependencies/gekkonet/GekkoLib`) with subframe input suggestions.

**Early testing has only been performed on Linux x86_64**. Cross-platform rollback, fiber, and networking ports for Windows x64 and macOS (x64 / ARM64) are implemented but uncompiled/untested on real hardware. It should work, though, it just needs testing!

---

## Playing with Rollback

### Recommended Flags

#### Direct 2-Player P2P Session (`--machine-session`)

**Player 1 (Host, port `27400`):**
```bash
./bin/Cemu_release \
  -g "/path/to/Super Smash Bros. for Wii U (USA).wua" \
  -m "/path/to/mlc01" \
  --boot-to-css \
  --input-delay 2 \
  --resim-opt 1 \
  --machine-session '{"slot":0,"port":27400,"delay":2,"controller":"gc","rtc":1767225600,"peers":[{"slot":1,"host":"<P2_IP>","port":27401}]}'
```

**Player 2 (Peer, port `27401`):**
```bash
./bin/Cemu_release \
  -g "/path/to/Super Smash Bros. for Wii U (USA).wua" \
  -m "/path/to/mlc01" \
  --boot-to-css \
  --input-delay 2 \
  --resim-opt 1 \
  --machine-session '{"slot":1,"port":27401,"delay":2,"controller":"gc","rtc":1767225600,"peers":[{"slot":0,"host":"<P1_IP>","port":27400}]}'
```

#### BrawlOnline.net Room (`--mods-room`)

```bash
./bin/Cemu_release \
  -g "/path/to/Super Smash Bros. for Wii U (USA).wua" \
  -m "/path/to/mlc01" \
  --user-dir "/path/to/BrawlOnline/User" \
  --boot-to-css \
  --mods-room '{"host":true,"build":{"hash":"<64 lowercase hex>","name":"Smash 4 Wii U v1.1.7"},"public":true,"controller":"gc","delay":2}'
```

#### Local Rollback / Deterministic Mode

```bash
./bin/Cemu_release \
  -g "/path/to/game.wua" \
  -m "/path/to/mlc01" \
  --rollback-netplay \
  --boot-to-css
```

### Core Rollback Runtime Flags

| Flag | Default | Description |
|---|---|---|
| `-g, --game <path>` | — | Wii U title to launch (`.wua`, `.rpx`, `.wud`, `.wux`) |
| `-m, --mlc <dir>` | — | Portable/canonical `mlc01` directory (all peers should share the same unlocked save + Update + DLC) |
| `--rollback-netplay` | off | Arm deterministic Poyo JIT + single-core scheduler + rollback engine (auto-enabled by `--machine-session` / `--mods-room`) |
| `--machine-session <json>` | — | Start a direct 2–4P GekkoNet P2P rollback session |
| `--mods-room <json>` | — | Host or join a BrawlOnline.net matchmaking room (`--user-dir` / `--online-dir` for launcher handoff) |
| `--input-delay <0..9>` | `2` | Local input delay in frames |
| `--resim-opt <0\|1\|2>` | `1` *(recommended)* | Game-specific resim optimization: **`1` (preferred default)** = 0-byte pixel-exact render skips (21 verified hooks on Smash 4 v1.1.7 + stall-safe `SKIP_DSP`, capturing most of Level 2's speedup with exact visuals); `0` = off (full-RAM GekkoNet checksums); `2` = optional aggressive skip (`BattleApp::updateGraphicsAndEffects`, adds minor extra speed at the cost of transient particle/camera visual drift during rollbacks) |
| `--boot-to-css` | off | Smash 4 USA v1.1.7 (`c80dd694`): skip intro movie & menus straight to CSS (also enables `--competitive-rules`) |
| `--competitive-rules` | follows `--boot-to-css` | Smash 4 USA v1.1.7: default to competitive singles (`2 Stock`, `6:00`, Items `None`/all `Off`, Pause `Off`, Team Attack `On`, Custom Fighters `Off`, `1.0x`, Damage Display `On`; pass `--competitive-rules=false` to keep vanilla rules) |
| `--harness-port <port>` | off | Enable v1 JSON-over-TCP automation harness on `127.0.0.1:<port>` |
| `--mute-audio` | off | Mute host audio output without affecting guest audio determinism |
| `--log-file <path>` | — | Write Cemu log output to a custom file path |

For full BrawlOnline.net launcher integration, `<User>/Online/` file schemas, Smash 4 Base + Update + DLC requirements, and harness automation docs, see [**docs/brawlonline-integration.md**](docs/brawlonline-integration.md).

---

## Building from Source

Clone with all submodules:

```bash
git clone --recursive https://github.com/AlephZeroChill/Cemu-Poyo.git
cd Cemu-Poyo
```

For full OS package lists (Arch, Debian/Ubuntu, Fedora, macOS Homebrew, Visual Studio), see [BUILD.md](BUILD.md).

### Canonical Build Commands

#### Linux (Clang + Ninja — Recommended)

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

Produces `bin/Cemu_release`.

#### Windows (Clang + Visual Studio Build Tools + Ninja)

Run PowerShell from a Visual Studio x64 Native Tools Command Prompt with `clang-cl`, CMake, Ninja, and `pkgconf` on `PATH` (vcpkg also provides `pkgconf.exe` automatically). `dependencies/poyo` requires Clang, so MSVC `cl.exe` is unsupported. Use the Visual Studio toolset that built your vcpkg packages. If you are switching compilers, use a fresh build directory.

```powershell
cmake -S . -B build/windows-clang-cl -G Ninja `
  -DCMAKE_C_COMPILER=clang-cl `
  -DCMAKE_CXX_COMPILER=clang-cl `
  "-DCMAKE_LINKER=$((Get-Command link.exe).Source)" `
  "-DCMAKE_AR=$((Get-Command lib.exe).Source)" `
  -DCMAKE_BUILD_TYPE=Release `
  -DENABLE_VCPKG=ON `
  -DENABLE_VULKAN=ON `
  -DENABLE_LIBUSB=ON `
  -DALLOW_PORTABLE=ON

cmake --build build/windows-clang-cl --target CemuBin
```

This uses Clang for compilation and Microsoft's linker for the static vcpkg packages, including libraries built with `/GL`. If `pkgconf.exe` is outside the default vcpkg host path and not on `PATH`, pass its full path as `-DPKG_CONFIG_EXECUTABLE`. Produces `bin/Cemu_release.exe` (uses the `x64-windows-static` vcpkg triplet automatically).

#### macOS (Apple Clang + Ninja)

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=release \
  -DENABLE_VCPKG=ON \
  -DENABLE_VULKAN=ON \
  -DENABLE_LIBUSB=ON \
  -DALLOW_PORTABLE=ON

cmake --build build --target CemuBin -j"$(sysctl -n hw.ncpu)"
```

Append `-DMACOS_BUNDLE=ON` to produce a `.app` bundle instead of a standalone executable.

### Canonical CMake Flags

| Flag | Default | Purpose |
|---|---:|---|
| `-DCMAKE_BUILD_TYPE=release` | — | Optimized build with LTO (`CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE=ON`); required for real-time rollback speeds |
| `-DENABLE_VCPKG=ON` | `ON` | Fetch and build pinned dependencies via bundled `dependencies/vcpkg` |
| `-DENABLE_VULKAN=ON` | `ON` | Vulkan renderer (required for decoupled offscreen Present thread & low-latency rollback) |
| `-DENABLE_LIBUSB=ON` | `ON` | Native WUP-028 GameCube controller adapter support (`HAS_GAMECUBE=1`) |
| `-DALLOW_PORTABLE=ON` | `ON` | Enables portable/sandboxed launcher layouts (`-m <mlc01>`, `--user-dir`) |
| `-DENABLE_WAYLAND=ON` | `ON` | Wayland + Gamescope support on Linux |
| `-DENABLE_OPENGL=ON` | `ON` (non-Apple) | Optional OpenGL backend |
| `-DENABLE_METAL=ON` | `ON` (Apple) | Metal backend on macOS |
| `-DMACOS_BUNDLE=OFF` | `OFF` | Build macOS `.app` bundle |

Rollback dependencies (`dependencies/poyo` with `POYO_WIIU=ON`, `dependencies/gekkonet/GekkoLib`, and `dependencies/brawlonline`) are configured automatically by the top-level [CMakeLists.txt](CMakeLists.txt).

---

## Upstream Cemu Links

- [Upstream Cemu Repository](https://github.com/cemu-project/Cemu)
- [Official Website](https://cemu.info)
- [Compatibility Wiki](https://wiki.cemu.info/wiki/Main_Page)
- [Setup Guide](https://cemu.cfw.guide)

## License

Cemu-Poyo inherits upstream Cemu's [Mozilla Public License 2.0](LICENSE.txt) for all Cemu source files and modifications. Exempt from this are files in the `dependencies/` directory (where each dependency's original license applies — e.g. GekkoNet BSD-2-Clause, ENet MIT, picojson BSD-2-Clause) and individual files in `src/` as specified in their file headers.
