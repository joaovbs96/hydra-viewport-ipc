"""Stands in for the main process: serves the producer's named pipe (Windows) or Unix domain socket and
runs test_producer --no-gpu against it, which makes no graphics device.

transport: the CPU frames (size, frame stamp, row order, colour space and metadata), a resize, one that is too large,
a stats request, input (a wheel step that is not a number is dropped), a texture-mode request (answered with CPU mode),
the close-on-exec flag of the producer's socket and stop pipe (Linux), a window that is hidden at first and asks for textures, the version
and caps negotiation (version 1 and 2 accepted; 3, a texture-only main and too large a size refused), and an unknown
pixel format or colour space (exit code 2).
shutdown: the steps, their order and the exit code after quit or SIGTERM (0), also when the parent dies next, and
after the loss of the parent or the connection (4), a main loop and a renderer that take longer than a step may (0),
the limits (7) for each of them, for a step that hangs, an output nobody reads and a main that never answers the
hello, an output that is closed before the last lines (0), and SIGTERM during the exit, which ends the process at once.

  python3 stand_in_main.py <test_producer> [--part transport|shutdown] [--frames N]
"""
import argparse
import json
import math
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

HEADER = struct.Struct("<IHH")
K_HELLO, K_CPU_FRAME, K_APP, K_STATS, K_MODE = 1, 4, 5, 6, 8
K_WELCOME, K_INPUT, K_RESIZE, K_VISIBILITY, K_SET_MODE, K_QUIT, K_STATS_REQ = 101, 103, 104, 105, 108, 109, 111
KEY_DOWN = struct.pack("<BBHIffff24s", 5, 0, 0, 0, 0, 0, 0, 0, b"a")

STEPS = ["finish the GPU work", "let go of the shared picture", "release the renderer", "close the connection"]
LIMIT_MS = 1500

if os.name == "nt":
    import _winapi

    class Connection:
        """The server end of a named pipe, with the calls of a socket that the tests use."""
        def __init__(self, handle):
            self.handle = handle

        def recv(self, n):
            try:
                return _winapi.ReadFile(self.handle, n)[0]
            except OSError:  # the producer closed its end
                return b""

        def sendall(self, data):
            _winapi.WriteFile(self.handle, data)

        def close(self):
            if self.handle:
                _winapi.CloseHandle(self.handle)
                self.handle = None

    class Server:
        def __init__(self):
            self.path = rf"\\.\pipe\hvp-test-{os.getpid()}-{time.perf_counter_ns():x}"
            byte_mode = 0
            self.conn = Connection(_winapi.CreateNamedPipe(
                self.path, _winapi.PIPE_ACCESS_DUPLEX | _winapi.FILE_FLAG_FIRST_PIPE_INSTANCE, byte_mode,
                1, 1 << 20, 1 << 20, 0, _winapi.NULL))

        def __enter__(self):
            return self

        def __exit__(self, *_):
            self.conn.close()

        def accept(self):
            try:
                _winapi.ConnectNamedPipe(self.conn.handle)
            except OSError as e:
                if e.winerror != 535:  # ERROR_PIPE_CONNECTED: it was faster
                    raise
            return self.conn
else:
    class Server:
        def __init__(self):
            self.folder = tempfile.TemporaryDirectory()
            self.path = os.path.join(self.folder.name, "hvp.sock")
            self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.server.bind(self.path)
            self.server.listen(1)
            self.server.settimeout(10)
            self.conn = None

        def __enter__(self):
            return self

        def __exit__(self, *_):
            if self.conn:
                self.conn.close()
            self.server.close()
            self.folder.cleanup()

        def accept(self):
            self.conn, _ = self.server.accept()
            self.conn.settimeout(10)
            return self.conn


def start(producer, server, *args):
    return subprocess.Popen([producer, "--hvp-pipe", server.path, "--no-gpu", *args], stderr=subprocess.PIPE, text=True)


def read_exact(conn, n):
    data = bytearray()
    while len(data) < n:
        chunk = conn.recv(n - len(data))
        if not chunk:
            raise EOFError("producer closed the socket")
        data += chunk
    return bytes(data)


def read_message(conn):
    length, kind, _ = HEADER.unpack(read_exact(conn, HEADER.size))
    payload = read_exact(conn, length)
    if kind == K_APP:
        return kind, None, payload
    (json_len,) = struct.unpack_from("<I", payload)
    return kind, json.loads(payload[4:4 + json_len]), payload[4 + json_len:]


def send(conn, kind, body=b""):
    conn.sendall(HEADER.pack(len(body), kind, 0) + body)


def drain(conn):
    """Reads until the producer closes the socket: a frame it is still sending would block it otherwise."""
    while conn.recv(1 << 20):
        pass


def stamp_frame(tail):
    """The frame number in the pixel stamp: cells of 4 pixels, three hex digits per cell (r, g, b)."""
    digits = []
    for cell in range(2):
        px = tail[(cell * 4 + 1) * 4:(cell * 4 + 1) * 4 + 3]  # row 0, inside the cell, BGRA
        b, g, r = px[0], px[1], px[2]
        digits += [round(r / 17), round(g / 17), round(b / 17)]
    value = 0
    for d in digits:
        value = value * 16 + d
    return value


def check_close_on_exec(pid):
    """Every socket and pipe the producer opened itself is closed in the processes it starts."""
    found = []
    for name in os.listdir(f"/proc/{pid}/fd"):
        target = os.readlink(f"/proc/{pid}/fd/{name}")
        if int(name) <= 2 or not target.startswith(("socket:", "pipe:")):
            continue
        with open(f"/proc/{pid}/fdinfo/{name}") as info:
            flags = next(int(line.split()[1], 8) for line in info if line.startswith("flags:"))
        assert flags & os.O_CLOEXEC, (name, target, oct(flags))
        found.append(target.split(":")[0])
    assert sorted(found) == ["pipe", "pipe", "socket"], found


def session(producer, frames, bottom_up=False):
    """Frames from the top row down, or from the bottom row up and with another colour space."""
    space = "p3" if bottom_up else "srgb"
    corner = b"\xff\x00\x00" if bottom_up else b"\x00\x00\xff"  # BGR at the left of the first row: blue below, red above
    args = ["--hvp-colorspace", space] + (["--bottom-up"] if bottom_up else [])
    with Server() as server:
        proc = start(producer, server, "--fps", "240", "--hvp-pool", "100000", *args)
        conn = server.accept()
        kind, hello, _ = read_message(conn)
        assert kind == K_HELLO and hello["caps"] == ["cpu"] and hello["capsMask"] == 2 and hello["v"] == 1 and hello["vmax"] == 2, hello
        size, asked = (256, 128), None
        send(conn, K_WELCOME, struct.pack("<IIIIfBBI", 2, os.getpid(), *size, 1.0, 1, 1, 2))
        seen = stats = mode = 0
        last_seq = -1
        replies = []
        while seen < frames or not stats or not mode:
            kind, meta, tail = read_message(conn)
            if kind == K_CPU_FRAME:
                assert (meta["fmt"], meta["cs"], meta["bottomUp"]) == ("bgra8", space, bottom_up), meta
                assert json.loads(meta["meta"]).keys() == {"t0", "inputs"}, meta
                assert tail[30 * 4:30 * 4 + 3] == corner, (tail[30 * 4:30 * 4 + 3], corner)
                assert len(tail) == meta["w"] * meta["h"] * 4, (len(tail), meta)
                assert meta["seq"] > last_seq, (meta["seq"], last_seq)
                assert stamp_frame(tail) == meta["seq"] & 0xFFFFFF, (stamp_frame(tail), meta["seq"])
                last_seq = meta["seq"]
                if (meta["w"], meta["h"]) == asked:
                    size, asked = asked, None
                    send(conn, K_RESIZE, struct.pack("<IIf", 16385, 1, 1.0))  # too large: the size stays
                    send(conn, K_STATS_REQ)
                    send(conn, K_INPUT, struct.pack("<BBHIffff24s", 4, 0, 0, 0, 1, 1, 0, math.nan, b""))  # dropped
                    send(conn, K_INPUT, KEY_DOWN)
                    send(conn, K_SET_MODE, b"\x00")
                assert (meta["w"], meta["h"]) == size, (meta, size)
                seen += 1
                if seen == 1 and sys.platform.startswith("linux"):
                    check_close_on_exec(proc.pid)  # connected, and the stop pipe made
                if seen == frames // 2:
                    asked = 320, 200
                    send(conn, K_RESIZE, struct.pack("<IIf", *asked, 1.0))
            elif kind == K_STATS:
                assert meta["cpu"] is True and meta["presented"] > 0, meta
                stats = 1
            elif kind == K_MODE:
                assert meta["mode"] == "cpu", meta
                assert replies == [b"input:5:0:0:a:0"], replies
                mode = 1
            elif kind == K_APP:
                replies.append(tail)
        send(conn, K_QUIT)
        drain(conn)
        rc = proc.wait(timeout=10)
        err = proc.stderr.read()
        assert rc == 0, (rc, err)
        for line in "pool 16", "resize 16385x1", "shutdown: quit requested":
            assert line in err, (line, err)
        print(f"session: {seen} CPU frames checked (stamps match seq), rows from the {'bottom' if bottom_up else 'top'}, resize ok, "
              f"too large a size refused, stats ok, input ok, texture request answered with cpu, quit rc {rc}")


def hidden_at_first(producer):
    """A window that is hidden in the welcome gets no frame until it shows. It asked for textures: the answer comes first."""
    with Server() as server:
        proc = start(producer, server, "--fps", "240")
        conn = server.accept()
        read_message(conn)
        send(conn, K_WELCOME, struct.pack("<IIIIfBB", 1, os.getpid(), 64, 64, 1.0, 0, 0))
        kind, mode, _ = read_message(conn)
        assert kind == K_MODE and mode["mode"] == "cpu", (kind, mode)
        time.sleep(0.5)  # for many frames
        send(conn, K_STATS_REQ)
        kind, stats, _ = read_message(conn)
        assert kind == K_STATS and stats["presented"] == 0, (kind, stats)
        send(conn, K_VISIBILITY, b"\x01")
        kind, _, _ = read_message(conn)
        assert kind == K_CPU_FRAME, kind
        send(conn, K_QUIT)
        drain(conn)
        rc = proc.wait(timeout=10)
        err = proc.stderr.read()
        assert rc == 0, (rc, err)
        print(f"hidden at first: no frame before the window shows, quit rc {rc}")


def shutdown_steps(err):
    """The names of the `[shutdown]` lines, in order, without their times."""
    lines = [line[len("[shutdown] "):] for line in err.splitlines() if line.startswith("[shutdown] ")]
    return [line.split(":")[0] if "after the request" in line else line for line in lines]


def end(producer, how, args=(), code=0, at_least=0, standing_at=None, keys=0):
    """Ends a running producer and checks its exit code and its steps.

    how: quit (a quit message), term (SIGTERM), parent (the main process dies, the connection stays open), connection,
    quit and parent (the main process asks and dies while the producer is still busy), or quit and term (SIGTERM once
    the connection is closed).
    at_least: the seconds it must take.
    standing_at: the step it must name when it reaches its limit; empty: the steps are not checked.
    keys: the key presses sent before.
    """
    with Server() as server:
        parent = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(60)"])
        proc = start(producer, server, "--fps", "30", "--hvp-step-limit", str(LIMIT_MS), *args)
        conn = server.accept()
        read_message(conn)
        send(conn, K_WELCOME, struct.pack("<IIIIfBB", 1, parent.pid, 64, 64, 1.0, 1, 1))
        read_message(conn)
        for _ in range(keys):
            send(conn, K_INPUT, KEY_DOWN)
        t0 = time.monotonic()
        if how == "quit":
            send(conn, K_QUIT)
            drain(conn)
        elif how == "quit and parent":
            send(conn, K_QUIT)
            time.sleep(1)  # the producer has read the message
            parent.kill()
            drain(conn)
        elif how == "quit and term":
            send(conn, K_QUIT)
            drain(conn)
            proc.terminate()
        elif how == "term":
            proc.terminate()
            drain(conn)
        elif how == "parent":
            parent.kill()
            drain(conn)
        else:
            conn.close()
        rc = proc.wait(timeout=20)
        took = time.monotonic() - t0
        err = proc.stderr.read()
        parent.kill()
        parent.wait()
        assert rc == code, (rc, err[-2000:])
        assert took >= at_least, (took, err[-2000:])
        got = shutdown_steps(err)
        if standing_at is None:
            assert got[:-1] == STEPS and got[-1].startswith(f"exit with code {code}"), got
        elif standing_at:
            assert got[-1] == f'still at "{standing_at}" after {LIMIT_MS} ms: the process ends itself', got
        print(f"end by {how} {' '.join(args)}: rc {rc} after {took:.2f} s")


def shutdown(producer):
    end(producer, "quit")
    if os.name != "nt":
        end(producer, "term")
    end(producer, "parent", code=4)
    end(producer, "connection", code=4)
    # A step that fails: the next ones run, and the exit code tells.
    for how in "quit", "connection":
        end(producer, how, ["--fail"], code=5)
    limit = {"code": 7, "at_least": LIMIT_MS / 1000}
    for how in "quit", "parent", "connection":
        end(producer, how, ["--hang", "gpu"], standing_at=STEPS[0], **limit)
    # The first cause counts.
    end(producer, "quit and parent", ["--busy", "3000"], at_least=2)
    # Busy for longer than a step may take: the producer still ends by itself, unless it reaches the longer limit.
    end(producer, "quit", ["--busy", "4000"], at_least=2)
    # More input than the producer keeps: the quit request behind it still arrives.
    end(producer, "quit", ["--busy", "1000", "--hvp-answer-limit", "5000"], keys=10000)
    end(producer, "quit", ["--busy", "30000", "--hvp-answer-limit", str(LIMIT_MS)], standing_at="finish the work in progress", **limit)
    end(producer, "quit", ["--release", "4000"], at_least=4)
    end(producer, "quit", ["--release", "30000", "--hvp-renderer-limit", str(LIMIT_MS)], standing_at="release the renderer", **limit)
    if os.name != "nt":  # Windows runs no exit handlers here
        end(producer, "quit and term", ["--exit", "30000"], code=-signal.SIGTERM, standing_at="")
        end(producer, "quit", ["--exit", "4000"], at_least=4)
        end(producer, "quit", ["--exit", "30000", "--hvp-exit-limit", str(LIMIT_MS)], standing_at="exit", **limit)
    # The producer blocks in its own output: the last line cannot be written, the process ends all the same.
    end(producer, "quit", ["--hang", "output"], standing_at="", **limit)
    never_welcomed(producer)
    output_closed(producer)


def never_welcomed(producer):
    """A main that takes the hello and never answers: the producer ends itself at its limit."""
    with Server() as server:
        proc = start(producer, server, "--hvp-answer-limit", str(LIMIT_MS))
        conn = server.accept()
        read_message(conn)
        rc = proc.wait(timeout=10)
        err = proc.stderr.read()
        assert rc == 7 and shutdown_steps(err) == [f'still at "connect to the main process" after {LIMIT_MS} ms: the process ends itself'], (rc, err)
        print(f"never welcomed: rc {rc}")
        conn.close()


def output_closed(producer):
    """A main that asks for the end and goes away: the producer writes its last lines into closed pipes."""
    with Server() as server:
        proc = subprocess.Popen([producer, "--hvp-pipe", server.path, "--no-gpu", "--release", "1000"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        conn = server.accept()
        read_message(conn)
        send(conn, K_WELCOME, struct.pack("<IIIIfBB", 1, os.getpid(), 64, 64, 1.0, 1, 1))
        read_message(conn)
        proc.stdout.close()
        proc.stderr.close()
        t0 = time.monotonic()
        send(conn, K_QUIT)
        drain(conn)
        rc = proc.wait(timeout=20)
        took = time.monotonic() - t0
        assert rc == 0 and took >= 1, (rc, took)  # the release takes 1 s, after two steps with a line each
        print(f"output closed: rc {rc} after {took:.2f} s")


def refused(producer, welcome, expect):
    """A Welcome the producer must refuse: it exits with its surface error, without frames."""
    with Server() as server:
        proc = start(producer, server)
        conn = server.accept()
        read_message(conn)
        send(conn, K_WELCOME, welcome)
        rc = proc.wait(timeout=10)
        err = proc.stderr.read()
        assert rc == 3 and expect in err, (rc, err)
        print(f"refused: rc {rc}, {err.strip()}")


def wrong_value(producer, option, value):
    """An unknown value: the producer names the ones it takes and exits with code 2, before it connects."""
    with Server() as server:
        proc = start(producer, server, option, value)
        rc = proc.wait(timeout=10)
        err = proc.stderr.read()
        assert rc == 2 and f"{option} needs" in err, (rc, err)
        print(f"wrong value: rc {rc}, {err.strip()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("producer")
    parser.add_argument("--part", choices=["transport", "shutdown"])
    parser.add_argument("--frames", type=int, default=200)
    args = parser.parse_args()
    if args.part != "shutdown":
        session(args.producer, args.frames)
        session(args.producer, args.frames, bottom_up=True)
        hidden_at_first(args.producer)
        refused(args.producer, struct.pack("<IIIIfBBI", 3, os.getpid(), 64, 64, 1.0, 1, 1, 2), "protocol version 3 not supported")
        refused(args.producer, struct.pack("<IIIIfBBI", 2, os.getpid(), 64, 64, 1.0, 0, 1, 1), "no CPU frames")
        refused(args.producer, struct.pack("<IIIIfBBI", 2, os.getpid(), 16385, 64, 1.0, 1, 1, 2), "pool creation failed")
        wrong_value(args.producer, "--hvp-format", "bgra")
        wrong_value(args.producer, "--hvp-colorspace", "rec709")
    if args.part != "transport":
        shutdown(args.producer)
    return 0


if __name__ == "__main__":
    sys.exit(main())
