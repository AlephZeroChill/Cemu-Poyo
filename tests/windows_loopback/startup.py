from collections import Counter
import select
import socket
import threading
import time

from peers import LOCALHOST, SLOTS, local_socket, require


STARTUP_CASES = {
    "retry": "hold",
    "threads": "threads",
    "timeout": "drop-input",
    "disconnect": "drop-input",
    "quit-hello": "hold",
    "quit-sync": "hello-only",
    "quit-input": "drop-input",
    "leave-input": "drop-input",
    "normal": "forward",
}


class Relay:
    def __init__(self, peer_ports, mode):
        self.mode = mode
        self.peer_ports = peer_ports
        self.seen = Counter()
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.sockets = []
        try:
            for _ in SLOTS:
                self.sockets.append(local_socket(socket.SOCK_DGRAM))
            self.ports = [sock.getsockname()[1] for sock in self.sockets]
            self.thread = threading.Thread(target=self.run, daemon=True)
            self.thread.start()
        except BaseException:
            for sock in self.sockets:
                sock.close()
            raise

    def close(self):
        self.stop.set()
        self.thread.join()
        for sock in self.sockets:
            sock.close()

    def saw_from_both(self, tag):
        with self.lock:
            return all(self.seen[slot, tag] for slot in SLOTS)

    def packets(self):
        with self.lock:
            return {f"{slot}:{tag}": count for (slot, tag), count in self.seen.items()}

    def run(self):
        while not self.stop.is_set():
            ready, _, _ = select.select(self.sockets, [], [], 0.05)
            for sock in ready:
                try:
                    data, addr = sock.recvfrom(4096)
                except ConnectionResetError:
                    continue
                slot = self.sockets.index(sock)
                if not data or addr != (LOCALHOST, self.peer_ports[slot]):
                    continue
                with self.lock:
                    self.seen[slot, data[0]] += 1
                mode = self.mode
                hello = len(data) == 40 and data[:2] == b"H\x02"
                if mode == "hold" or (mode == "hello-only" and not hello):
                    continue
                # GekkoNet sends gameplay inputs as tag 1. Other packets still reach the peer.
                if mode == "drop-input" and data[0] == 1:
                    continue
                if mode in ("ram", "threads") and hello:
                    offset = 24 if mode == "ram" else 32
                    altered = bytearray(data)
                    altered[offset] ^= 1
                    data = altered
                self.sockets[1 - slot].sendto(data, (LOCALHOST, self.peer_ports[1 - slot]))


def phase(pair, name, timeout=45, slots=SLOTS):
    return pair.wait(name, lambda states: all(s["netplay"]["phase"] == name for s in states),
                     timeout=timeout, slots=slots)


def cleared(pair, states, slots=SLOTS):
    for slot, state in zip(slots, states):
        net = state["netplay"]
        require(not net["connected"] and net["frame"] == 0 and net["confirmed_frame"] == -1,
                f"Peer {slot} netplay counters survived cleanup: {net}")
        require(not any(peer["connected"] for peer in net["peers"]), f"Peer {slot} retained a remote peer")
        require(pair.command(slot, "rollback_timings")["hot_pages"] == 0,
                f"Peer {slot} retained rollback pages")
        with socket.socket(type=socket.SOCK_DGRAM) as probe:
            probe.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            probe.bind((LOCALHOST, pair.udp[slot]))


def mismatch(pair):
    states = phase(pair, "error")
    errors = [state["netplay"]["error"] for state in states]
    require(all("Initial state mismatch" in error for error in errors), str(errors))
    cleared(pair, states)


def confirm(pair, frames, label):
    states = pair.wait(label, lambda states: all(state["netplay"]["confirmed_frame"] >= frames
                                               for state in states), gameplay=True)
    return states


def run_startup(pair, relay, case):
    if case == "retry":
        pair.wait("hello_received", lambda _: relay.saw_from_both(ord("H")))
        pair.together(lambda slot: pair.command(slot, "pause"))
        relay.mode = "ram"
        mismatch(pair)
        pair.wait("paused_after_cleanup", lambda states: all(state["frame"] == 2 for state in states))
        relay.mode = "forward"
        pair.together(lambda slot: pair.command(slot, "netplay_start"))
        pair.together(lambda slot: pair.command(slot, "resume"))
        confirm(pair, 12, "retry_connected")
    elif case == "threads":
        mismatch(pair)
        frames = [state["frame"] for state in pair.status()]
        pair.wait("boot_resumed", lambda states: all(s["frame"] > frame + 5 and s["netplay"]["phase"] == "error"
                                                     for s, frame in zip(states, frames)))
    elif case == "timeout":
        phase(pair, "waiting_input")
        start = time.monotonic()
        states = phase(pair, "error", timeout=35)
        elapsed = time.monotonic() - start
        require(all(s["netplay"]["error"] == "First GameCube input timed out" for s in states), str(states))
        require(relay.saw_from_both(1) and relay.saw_from_both(7), "Missing startup input or keepalive packets")
        require(elapsed >= 20, f"First-input timeout fired after only {elapsed:.2f} seconds")
        cleared(pair, states)
        pair.record("deadline", {"seconds_after_waiting_input": elapsed})
    elif case == "disconnect":
        phase(pair, "waiting_input")
        pair.quit(1)
        start = time.monotonic()
        states = phase(pair, "error", timeout=25, slots=(0,))
        require(states[0]["netplay"]["error"] == "Peer disconnected during startup", str(states))
        cleared(pair, states, slots=(0,))
        pair.record("deadline", {"seconds_after_peer_quit": time.monotonic() - start})
    elif case == "quit-hello":
        pair.wait("hello_blocked", lambda _: relay.saw_from_both(ord("H")))
        pair.together(pair.quit)
    elif case == "quit-sync":
        phase(pair, "starting")
        pair.together(pair.quit)
    elif case == "quit-input":
        phase(pair, "waiting_input")
        pair.together(pair.quit)
    elif case == "leave-input":
        phase(pair, "waiting_input")
        replies = pair.together(lambda slot: pair.command(slot, "netplay_leave"))
        require(replies == [{"left": True}, {"left": True}], str(replies))
        cleared(pair, phase(pair, "stopped"))
    elif case == "normal":
        confirm(pair, 300, "normal_connected")
