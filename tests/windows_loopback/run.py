"""Run the Windows x64 Smash 4 two-peer loopback suites."""

import argparse
from contextlib import closing
from datetime import datetime
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from gameplay import GAMEPLAY_CASES, run_gameplay
from peers import Pair, require
from startup import STARTUP_CASES, Relay, run_startup


ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True, help="Windows x64 Cemu Release binary")
    parser.add_argument("--game", type=Path, required=True, help="Smash 4 USA v1.1.7 WUA with DLC")
    parser.add_argument("--mlc", type=Path, required=True, help="mlc01 directory with the canonical Smash save")
    parser.add_argument("--settings", type=Path, required=True, help="Cemu settings.xml configured for Vulkan")
    parser.add_argument("--shader-cache", type=Path, help="optional shaderCache directory to seed both peers")
    parser.add_argument("--assets", type=Path, help="directory containing gameProfiles and resources")
    parser.add_argument("--work-dir", type=Path, default=ROOT / "build/windows-two-peer",
                        help="persistent scratch directory for both peers and test results")
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument("--suite", choices=("all", "startup", "gameplay"), default="all")
    selection.add_argument("--case", choices=(*STARTUP_CASES, *GAMEPLAY_CASES))
    args = parser.parse_args()
    if sys.platform != "win32":
        parser.error("this runner requires Windows")

    for name in ("exe", "game", "mlc", "settings", "shader_cache", "assets", "work_dir"):
        path = getattr(args, name)
        if path is not None:
            setattr(args, name, path.resolve())
    for path in (args.exe, args.game, args.settings):
        if not path.is_file():
            parser.error(f"file missing: {path}")
    for path in (args.mlc, args.shader_cache):
        if path is not None and not path.is_dir():
            parser.error(f"directory missing: {path}")

    asset_dirs = ("gameProfiles", "resources")
    if args.assets is None:
        args.assets = next((path for path in (args.exe.parent, ROOT / "bin")
                            if all((path / name).is_dir() for name in asset_dirs)), None)
    if args.assets is None or not all((args.assets / name).is_dir() for name in asset_dirs):
        parser.error("supply --assets with a directory containing gameProfiles and resources")
    if any(args.work_dir.is_relative_to(seed) for seed in (args.mlc, args.shader_cache) if seed):
        parser.error("the work directory must be outside the MLC and shader cache seed directories")

    cases = (args.case,) if args.case else {
        "all": (*STARTUP_CASES, *GAMEPLAY_CASES),
        "startup": tuple(STARTUP_CASES),
        "gameplay": tuple(GAMEPLAY_CASES),
    }[args.suite]
    try:
        return run(args, asset_dirs, cases)
    except (OSError, RuntimeError) as error:
        print(error, file=sys.stderr)
        return 1


def run(args, asset_dirs, cases):
    import msvcrt

    apps = args.work_dir / "startup-gameplay-apps"
    apps.mkdir(parents=True, exist_ok=True)
    with (apps / "runner.lock").open("a+b") as lock:
        try:
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as error:
            raise RuntimeError(f"Another runner is using {apps}") from error

        with args.exe.open("rb") as source:
            digest = hashlib.file_digest(source, "sha256").hexdigest()
        executables = tuple(apps / f"p{slot}/Cemu_release.exe" for slot in range(2))
        env = {key: value for key, value in os.environ.items()
               if not key.upper().startswith(("CEMU_", "PPR_", "GCADAPTER_"))}
        env["CEMU_GC_ADAPTER"] = "1"
        for exe in executables:
            exe.parent.mkdir(exist_ok=True)
            require(not (exe.parent / "portable").exists(),
                    f"Move the previous run's portable profile out of {exe.parent} before retrying")
            installed_digest = None
            if exe.is_file():
                with exe.open("rb") as installed:
                    installed_digest = hashlib.file_digest(installed, "sha256").hexdigest()
            if installed_digest != digest:
                shutil.copy2(args.exe, exe)
            for name in asset_dirs:
                if args.assets != exe.parent:
                    shutil.copytree(args.assets / name, exe.parent / name, dirs_exist_ok=True)

        prefix = datetime.now().strftime("run-%Y%m%d-%H%M%S-")
        results = Path(tempfile.mkdtemp(prefix=prefix, dir=args.work_dir))
        print(f"Results: {results}\nExecutable SHA-256: {digest}", flush=True)
        (results / "inputs.json").write_text(json.dumps({
            "exe": str(args.exe), "sha256": digest, "game": str(args.game),
            "mlc": str(args.mlc), "settings": str(args.settings),
            "shader_cache": str(args.shader_cache) if args.shader_cache else None,
        }, indent=2), encoding="utf-8")

        outcomes = {}
        for case in cases:
            print(f"Running {case}", flush=True)
            pair = Pair(args, executables, env, results / case)
            try:
                with pair:
                    if case in STARTUP_CASES:
                        with closing(Relay(pair.udp, STARTUP_CASES[case])) as relay:
                            pair.launch(relay.ports, opt=0)
                            run_startup(pair, relay, case)
                            pair.finish()
                            pair.record("packets", relay.packets())
                    else:
                        latency, opt = GAMEPLAY_CASES[case]
                        pair.launch(pair.udp[::-1], opt=opt, latency=latency)
                        run_gameplay(pair, latency, opt)
                        pair.finish()
                outcomes[case] = {"passed": True, "exit_codes": [p.returncode for p in pair.processes]}
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
                outcomes[case] = {"passed": False, "error": str(error)}
            (results / "summary.json").write_text(json.dumps(outcomes, indent=2), encoding="utf-8")
            print(f"{case}: {outcomes[case].get('error', 'passed')}", flush=True)

        passed = sum(outcome["passed"] for outcome in outcomes.values())
        print(f"{passed}/{len(cases)} passed. Results: {results}", flush=True)
        return int(passed != len(cases))


if __name__ == "__main__":
    sys.exit(main())
