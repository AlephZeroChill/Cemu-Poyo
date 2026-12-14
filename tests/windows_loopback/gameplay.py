from peers import require


GAMEPLAY_CASES = {
    "boot0-checksums": (0, 0),
    "boot40-checksums": (40, 0),
    "boot0-default": (0, None),
    "boot40-default": (40, None),
}

# Smash 4 USA v1.1.7 with DLC and the canonical save. Dismiss the album prompt,
# join with both pads, select fighters, then select the stage with P1.
# Each entry is (start frame, duration, GameCube buttons, stick x, stick y).
MENU = (
    ((600, 18, 1, 0, 0), (690, 18, 1, 0, 0), (850, 8, 1, 0, 0),
     (1000, 28, 0, 0, 1), (1090, 8, 1, 0, 0), (1180, 8, 256, 0, 0), (1420, 8, 1, 0, 0)),
    ((850, 8, 1, 0, 0), (1000, 28, 0, 0, 1), (1090, 8, 1, 0, 0)),
)


def submit(pair, points, base):
    def send(slot):
        steps = [dict(start=base + start, duration=duration, buttons=buttons, stick_x=x, stick_y=y)
                 for start, duration, buttons, x, y in points[slot]]
        result = pair.command(slot, "pad_script", {"port": slot, "gc": True, "steps": steps})
        require(result["steps"] == len(steps), f"Peer {slot} did not install all inputs: {result}")
        return result

    return pair.together(send)


def screenshots(pair, name):
    def capture(slot):
        path = pair.result / f"{name}-p{slot}.png"
        pair.command(slot, "screenshot", {"path": str(path), "timeout_ms": 10000}, timeout=12)
        with path.open("rb") as png:
            require(png.read(8) == b"\x89PNG\r\n\x1a\n", f"Invalid screenshot: {path}")

    pair.together(capture)


def connected(state):
    net = state["netplay"]
    return net["connected"] and len(net["peers"]) == 1 and net["peers"][0]["connected"]


def wait_confirmed(pair, label, target):
    def advanced(states):
        require(all(connected(s) for s in states), f"{label}: peer disconnected")
        return all(s["netplay"]["confirmed_frame"] >= target for s in states)

    return pair.wait(label, advanced, timeout=240, poll=0.25, gameplay=True)


def run_gameplay(pair, latency, opt):
    pair.record("menu-inputs", {"base": 0, "points": MENU, "accepted": submit(pair, MENU, 0)})
    pair.check_boot_frame()
    pair.wait("connection", lambda states: all(connected(s) for s in states), timeout=60, gameplay=True)
    wait_confirmed(pair, "match-start", max(step[0] for steps in MENU for step in steps) + 650)
    screenshots(pair, "gameplay-before")
    base = max(state["netplay"]["frame"] for state in pair.status()) + 90
    battle = [tuple((i * 20 + slot * 5, 10, (1, 0, 2, 4)[i % 4], (-1)**(i // 2 + slot) * 0.85, 0)
                    for i in range(36)) for slot in range(2)]
    pair.record("gameplay-inputs", {"base": base, "points": battle, "accepted": submit(pair, battle, base)})
    before = wait_confirmed(pair, "gameplay-before", base - 24)
    require(all(s["netplay"]["frame"] < base for s in before), "Input started before the first sample")
    wait_confirmed(pair, "gameplay-midpoint", base + 320)
    screenshots(pair, "gameplay")
    after = wait_confirmed(pair, "gameplay-after", base + 720)

    stats = []
    for slot, (before_state, after_state) in enumerate(zip(before, after)):
        first, last = before_state["netplay"], after_state["netplay"]
        require(last["confirmed_frame"] - first["confirmed_frame"] >= 600,
                f"Peer {slot} confirmed fewer than 600 gameplay frames")
        if latency == 40:
            for metric in ("count", "frames"):
                require(last["rollback"][metric] > first["rollback"][metric],
                        f"Peer {slot} {metric} did not increase during gameplay with simulated latency")
        log_path = pair.executables[slot].parent / "portable/log.txt"
        log = log_path.read_text(encoding="utf-8", errors="replace")
        mode = "enabled" if opt == 0 else "disabled"
        require(f"GekkoNet checksum comparison {mode}" in log, f"Peer {slot} used the wrong settings")
        require("ram=MATCH thr=MATCH" in log and "[Poyo] Reserved 4 GiB Wii U guest space" in log,
                f"Peer {slot} did not log matching startup state and Poyo startup")
        require("GEKKONET DESYNC DETECTED" not in log, f"Peer {slot} logged a checksum mismatch")
        stats.append({"confirmed": [first["confirmed_frame"], last["confirmed_frame"]],
                      "rollback": [first["rollback"], last["rollback"]]})
    pair.record("gameplay-stats", stats)
    print(f"Confirmed gameplay frames: {[stat['confirmed'] for stat in stats]}", flush=True)
