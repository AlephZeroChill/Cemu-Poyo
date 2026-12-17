from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import ctypes
from ctypes import wintypes
import json
import os
import shutil
import socket
import subprocess
import time


LOCALHOST = "127.0.0.1"
SLOTS = (0, 1)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def local_socket(kind):
    sock = socket.socket(type=kind)
    try:
        if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        sock.bind((LOCALHOST, 0))
    except OSError:
        sock.close()
        raise
    return sock


class PerformanceInfo(ctypes.Structure):
    _fields_ = [("size", wintypes.DWORD)] + [(name, ctypes.c_size_t) for name in (
        "commit", "limit", "peak", "physical", "available", "cache", "kernel", "paged", "nonpaged", "page_size",
    )] + [(name, wintypes.DWORD) for name in ("handles", "processes", "threads")]


class Pair:
    def __init__(self, args, executables, env, result):
        self.args = args
        self.executables = executables
        self.env = env
        self.result = result
        self.processes = []
        self.profiles = []
        self.quit_replies = [None, None]
        self.forced = [False, False]
        self.peak_commit_gib = 0.0
        self.resources = ExitStack()

    def __enter__(self):
        self.result.mkdir()
        try:
            sockets = [self.resources.enter_context(local_socket(kind))
                       for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM) for _ in SLOTS]
            self.port_reservations = sockets
            ports = [sock.getsockname()[1] for sock in sockets]
            self.tcp, self.udp = ports[:2], ports[2:]
            self.pool = self.resources.enter_context(ThreadPoolExecutor(max_workers=2))
            self.history = self.resources.enter_context((self.result / "status.jsonl").open(
                "w", encoding="utf-8", buffering=1))
        except BaseException:
            self.resources.close()
            raise
        return self

    def __exit__(self, exc_type, exc, traceback):
        try:
            self.together(self.cleanup, range(len(self.processes)))
            self.record("quit", {"replies": self.quit_replies, "forced": self.forced,
                                 "exit_codes": [process.returncode for process in self.processes]})
            self.record("memory", {"peak_system_commit_gib": round(self.peak_commit_gib, 2)})
            for live, saved in self.profiles:
                if live.exists():
                    live.rename(saved)
        finally:
            self.resources.close()

    def record(self, name, data):
        (self.result / f"{name}.json").write_text(json.dumps(data, indent=2), encoding="utf-8")

    def together(self, operation, slots=SLOTS):
        return list(self.pool.map(operation, slots))

    def launch(self, remote_ports, opt=None, latency=0):
        env = {**self.env, "CEMU_NET_SIM_LATENCY_MS": str(latency)}
        launches = []
        for slot, exe in enumerate(self.executables):
            profile = exe.parent / "portable"
            saved = self.result / f"p{slot}" / "portable"
            saved.parent.mkdir()
            profile.mkdir()
            self.profiles.append((profile, saved))
            shutil.copy2(self.args.settings, profile / "settings.xml")
            shutil.copytree(self.args.mlc, profile / "mlc01")
            if self.args.shader_cache:
                shutil.copytree(self.args.shader_cache, profile / "shaderCache")
            session = dict(slot=slot, port=self.udp[slot], delay=0, controller="gc", rtc=1767225600,
                           start_boot_frame=1, peers=[dict(slot=1 - slot, host=LOCALHOST, port=remote_ports[slot])])
            launch = [str(exe), "-g", str(self.args.game), "-m", str(profile / "mlc01"), "--boot-to-css",
                      "--harness-port", str(self.tcp[slot]), "--machine-session", json.dumps(session)]
            if opt is not None:
                launch.extend(("--resim-opt", str(opt)))
            launches.append(launch)
        self.record("setup", {"launches": launches, "latency_ms": latency, "opt": opt,
                              "harness_ports": self.tcp, "session_ports": self.udp})
        for slot, launch in enumerate(launches):
            self.port_reservations[slot].close()
            self.port_reservations[slot + 2].close()
            self.processes.append(subprocess.Popen(launch, cwd=self.executables[slot].parent, env=env))
        self.wait("harness", lambda states: True, timeout=20)
        self.together(self.neutral_pads)
        self.check_boot_frame()

    def command(self, slot, name, args=None, timeout=3):
        with socket.create_connection((LOCALHOST, self.tcp[slot]), timeout=timeout) as conn:
            request = {"id": 1, "cmd": name, "args": args or {}}
            conn.sendall(json.dumps(request).encode() + b"\n")
            with conn.makefile("rb") as reply:
                raw = reply.readline()
        if not raw:
            raise ConnectionError(f"Peer {slot} closed the harness connection during {name}")
        response = json.loads(raw)
        require(response["ok"], f"Peer {slot} {name}: {response.get('error')}")
        return response["result"]

    def neutral_pads(self, slot):
        for port in SLOTS:
            self.command(slot, "pad_set", {"port": port, "gc": True})

    def check_boot_frame(self):
        frames = self.together(lambda slot: self.command(slot, "status")["frame"])
        require(frames == [0, 0], f"Boot inputs had to be installed before frame 1, got {frames}")

    def status(self, slots=SLOTS):
        states = self.together(lambda slot: self.command(slot, "status"), slots)
        self.history.write(json.dumps({"time": time.monotonic(), "slots": slots, "peers": states}) + "\n")
        return states

    def check_memory(self):
        info = PerformanceInfo()
        if not ctypes.windll.psapi.GetPerformanceInfo(ctypes.byref(info), ctypes.sizeof(info)):
            raise ctypes.WinError()
        commit = info.commit * info.page_size / 2**30
        limit = info.limit * info.page_size / 2**30
        self.peak_commit_gib = max(self.peak_commit_gib, commit)
        require(limit - commit > min(4, limit * 0.1),
                f"Windows memory commit reached {commit:.1f} of {limit:.1f} GiB")

    def wait(self, label, predicate, timeout=45, slots=SLOTS, poll=0.1, gameplay=False):
        deadline = time.monotonic() + timeout
        last = None
        progress = None
        progress_time = time.monotonic()
        while time.monotonic() < deadline:
            self.check_memory()
            for slot in slots:
                code = self.processes[slot].poll()
                require(code is None, f"{label}: peer {slot} exited with code {code}")
            try:
                states = self.status(slots)
            except (ConnectionError, TimeoutError):
                time.sleep(poll)
                continue
            nets = [state["netplay"] for state in states]
            last = [(net["phase"], net["error"]) for net in nets]
            if gameplay:
                require(not any(error or phase in ("error", "stopped") for phase, error in last),
                        f"{label}: session stopped: {last}")
                require(not any(net["desyncs"] for net in nets), f"{label}: GekkoNet reported a desync")
                frames = [(state["frame"], net["confirmed_frame"]) for state, net in zip(states, nets)]
                if frames != progress:
                    progress, progress_time = frames, time.monotonic()
                require(time.monotonic() - progress_time < 30, f"{label}: stopped advancing at {frames}")
            if predicate(states):
                self.record(label, states)
                return states
            time.sleep(poll)
        raise TimeoutError(f"{label} timed out: {last}")

    def quit(self, slot):
        process = self.processes[slot]
        self.quit_replies[slot] = self.command(slot, "quit")
        require(self.quit_replies[slot].get("quitting"), f"Peer {slot} did not acknowledge quit")
        require(process.wait(timeout=10) == 0, f"Peer {slot} exited with code {process.returncode}")

    def finish(self):
        self.together(self.quit, [slot for slot in SLOTS if self.quit_replies[slot] is None])
        require(all(process.returncode == 0 for process in self.processes), "A peer failed to quit cleanly")

    def cleanup(self, slot):
        process = self.processes[slot]
        if process.poll() is not None:
            return
        try:
            self.quit(slot)
        except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired):
            if process.poll() is None:
                self.forced[slot] = True
                process.kill()
                process.wait(timeout=10)
