# Windows two-peer loopback tests

Use Python 3.11 or newer and a Windows x64 Release build of Cemu with Vulkan and portable mode enabled. Supply a local Smash 4 USA v1.1.7 WUA with DLC, an `mlc01` containing the matching canonical save, and a Cemu `settings.xml` configured for Vulkan. The gameplay input sequence expects the canonical save with fighters and stages unlocked and one-time DLC prompts dismissed. A warmed shader cache is optional.

Run this PowerShell command from the repository root.

```powershell
python -B tests/windows_loopback/run.py `
  --exe bin/Cemu_release.exe `
  --game 'D:\games\Smash 4 USA.wua' `
  --mlc 'D:\test-data\mlc01' `
  --settings 'D:\test-data\settings.xml' `
  --shader-cache 'D:\test-data\shaderCache'
```

The runner finds `gameProfiles` and `resources` beside the executable or under the repository's `bin` directory. Use `--assets` for a different layout. Use `--suite startup` or `--suite gameplay` for one suite, or `--case boot40-checksums` for one case. `--help` lists all cases.

Every case uses the same two executable paths under `build/windows-two-peer/startup-gameplay-apps/p0` and `p1`. Keep `--work-dir` consistent across runs so Windows Defender sees those same paths. Harness connections, direct peer addresses, and the startup relay use `127.0.0.1`. Cemu's direct-session UDP listener can still trigger a firewall prompt. The runner uses the current firewall settings and reports connection failures in the case results.

Each case gets independent copies of the MLC, settings, and optional shader cache. The runner archives those profiles with Cemu logs, peer status, and gameplay screenshots under a new `build/windows-two-peer/run-*` directory, so a full run can use substantial disk space. `inputs.json` identifies the executable by SHA-256, and `summary.json` reports each outcome. The command exits with status 1 if any case fails. Compare gameplay screenshots with the expected match when validating a new save or settings file.

The startup suite covers normal connection, RAM mismatch and retry, thread mismatch, first-input timeout, disconnect, quit during hello/sync/first input, and leave during first input. The gameplay suite plays a scripted match segment at 0 ms and 40 ms of simulated latency, each with full checksums and with default Smash settings. At 40 ms the peers must confirm at least 600 frames of scripted gameplay and both report additional rollbacks. The full-checksum cases verify zero reported desyncs. Every case checks clean peer exits.
