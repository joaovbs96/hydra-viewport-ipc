"""Checks hydra_viewport_host with PrismRT, and only with it: PrismRT's render settings, then the free camera's pose, the
selection, saved pictures and a hidden background.

The scene has its own settings prim, /Render/Settings. Its values must stay out of the host's settings, and the values of
the app's layer must arrive and go away with it.

  python3 settings_test.py <hydra_viewport_host>

It needs a graphics card, a host that was built with an install of PrismRT, and the environment of that install.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
import threading
import zlib

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "surface", "test"))
from stand_in_main import HEADER, K_APP, K_CPU_FRAME, K_QUIT, K_WELCOME, Server, drain, read_exact, send  # noqa: E402

K_READY, K_APP_IN = 106, 107
LIMIT_S = 180

SAMPLES, BUDGET = "prism:sampling:samples", "prism:device:cacheBudgetGB"
SCENE = f"""#usda 1.0
(
    renderSettingsPrimPath = "/Render/Settings"
)
def Cube "Box" {{
    color3f[] primvars:displayColor = [(0.2, 0.4, 0.6)]
}}
def DistantLight "Sun" {{}}
def Camera "Cam" {{
    float focalLength = 50
    float horizontalAperture = 20
    float verticalAperture = 20
    double3 xformOp:translate = (0, 0, 8)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}}
def Mesh "Wall" {{
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0, 1, 2, 3]
    point3f[] points = [(98, -2, 0), (102, -2, 0), (102, 2, 0), (98, 2, 0)]
    color3f[] primvars:displayColor = [(0.9, 0.1, 0.1), (0.1, 0.9, 0.1), (0.1, 0.1, 0.9), (0.9, 0.9, 0.9)] (
        interpolation = "vertex"
    )
    uniform token subdivisionScheme = "none"
}}
def Camera "Near" (
    inherits = </Cam>
) {{
    double3 xformOp:translate = (100, 0, 4)
}}
def Scope "Render"
{{
    def RenderSettings "Settings"
    {{
        int {SAMPLES} = 7
        float {BUDGET} = 3
    }}
}}
"""


def png_pixels(data):
    """The (r, g, b, a) of every pixel of an 8 bit RGBA PNG."""
    at, packed = 8, b""
    while at < len(data):
        size, kind = struct.unpack_from(">I4s", data, at)
        if kind == b"IHDR":
            width, height, depth, colour = struct.unpack_from(">IIBB", data, at + 8)
            assert (depth, colour) == (8, 6), (depth, colour)
        elif kind == b"IDAT":
            packed += data[at + 8:at + 8 + size]
        at += 12 + size
    raw, line, out = zlib.decompress(packed), bytearray(width * 4), []
    for y in range(height):
        kind, row = raw[y * (width * 4 + 1)], bytearray(raw[y * (width * 4 + 1) + 1:(y + 1) * (width * 4 + 1)])
        for i in range(len(row)):
            a, b, c = row[i - 4] if i >= 4 else 0, line[i], line[i - 4] if i >= 4 else 0
            paeth = min((a, b, c), key=lambda v: abs(a + b - c - v))
            row[i] = (row[i] + (0, a, b, (a + b) // 2, paeth)[kind]) & 255
        line = row
        out += [tuple(row[i:i + 4]) for i in range(0, width * 4, 4)]
    return out


class Session:
    def __init__(self, host, scene, *options):
        self.server = Server()
        self.err = tempfile.TemporaryFile()
        self.proc = subprocess.Popen([host, "--renderer", "HdPrismRendererPlugin", "--scene", scene,
                                      "--hvp-pipe", self.server.path, *options], stderr=self.err)
        self.guard = threading.Timer(LIMIT_S, self.proc.kill)  # a host that never answers ends the read
        self.guard.daemon = True
        self.guard.start()
        self.conn = self.server.accept()
        self.read()
        send(self.conn, K_WELCOME, struct.pack("<IIIIfBBI", 2, os.getpid(), 64, 64, 1.0, 1, 1, 2))
        self.id = 0
        self.frames = 0

    def read(self):
        length, kind, _ = HEADER.unpack(read_exact(self.conn, HEADER.size))
        body = read_exact(self.conn, length)
        if kind == K_CPU_FRAME:
            self.frames += 1
            send(self.conn, K_READY, struct.pack("<I", self.frames))
        return kind, body

    def call(self, op, **args):
        self.id += 1
        send(self.conn, K_APP_IN, json.dumps({"id": self.id, "op": op, **args}).encode())
        while True:
            kind, body = self.read()
            if kind == K_APP:
                m = json.loads(body)
                if m.get("re") == self.id:
                    return m

    def picture(self, rev):
        """The pixels of the first converged frame drawn after the message with this rev."""
        while True:
            kind, body = self.read()
            if kind != K_CPU_FRAME:
                continue
            size = struct.unpack_from("<I", body)[0]  # a JSON header, the host's metadata a string in it
            meta = json.loads(json.loads(body[4:4 + size])["meta"])
            if meta["rv"] >= rev and meta["conv"]:
                return body[-64 * 64 * 4:]

    def save(self, path):
        assert self.call("save", path=path, aov="color")["ok"]
        with open(path, "rb") as f:
            return f.read()

    def values(self):
        return self.call("discover", settingValues=[SAMPLES, BUDGET])["settingValues"]

    def values_after_a_frame(self):
        """A settings change reaches the renderer with the next frame it draws."""
        seen = self.frames
        while self.frames < seen + 2:
            self.read()
        return self.values()

    def end(self):
        send(self.conn, K_QUIT)
        drain(self.conn)
        rc = self.proc.wait(timeout=60)
        self.guard.cancel()
        self.err.seek(0)
        err = self.err.read().decode("utf-8", "replace")
        self.server.conn.close()
        return rc, err


def layer(value):
    return ('#usda 1.0\ndef Scope "__HydraHost"\n{\n def RenderSettings "Settings"\n {\n'
            f'  int {SAMPLES} = {value}\n }}\n}}\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("host")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        scene = os.path.join(folder, "settings.usda").replace("\\", "/")
        with open(scene, "w", encoding="utf-8") as f:
            f.write(SCENE)
        s = Session(os.path.abspath(args.host), scene)
        while not s.frames:
            s.read()
        start = s.values()
        print("the scene alone:", start)
        assert start[SAMPLES] != 7 and start[BUDGET] != 3, start
        assert s.call("usda", slot="settings", text=layer(5))["ok"]
        changed = s.values_after_a_frame()
        print("with the app's layer:", changed)
        assert changed[SAMPLES] == 5 and changed[BUDGET] == start[BUDGET], changed
        assert s.call("usda-clear", slot="settings")["ok"]
        cleared = s.values_after_a_frame()
        print("layer cleared:", cleared)
        assert cleared == start, (cleared, start)
        pose = {"target": [0.1, -0.2, 0.30000000000000004], "yaw": 1.2345678901234567, "pitch": -0.5,
                "distance": 7.25, "fov": 33.3}
        assert s.call("viewport", freeCamera=pose)["freeCamera"] == pose
        assert s.call("viewport", freeCamera=True)["freeCamera"] == pose
        assert not s.call("viewport", freeCamera={"yaw": 1})["ok"]
        before = s.call("ping")["rev"]
        refused = s.call("viewport", display={"mode": "srgb"})
        assert (refused["ok"], refused["displayMode"], refused["rev"]) == (False, "sRGB", before), refused
        print("the free camera's pose arrives and is read back")
        bare = s.picture(s.call("viewport", select=[])["rev"])
        plain = s.save(os.path.join(folder, "plain.png"))
        outlined = s.picture(s.call("viewport", select=["/Box"])["rev"])
        assert outlined != bare, "the selection does not show"
        assert s.save(os.path.join(folder, "selected.png")) == plain
        print("a save with a selection equals one without")
        # No dome: the background is hidden. The box's front face is one colour, at its partly covered pixels too.
        s.picture(s.call("viewport", camera="/Cam", select=[])["rev"])
        pixels = png_pixels(s.save(os.path.join(folder, "alpha.png")))
        face = pixels[len(pixels) // 2 + 32]
        edges = [p for p in pixels if 64 <= p[3] < 255]
        assert face[3] == 255 and pixels[0] == (0, 0, 0, 0) and edges, (face, pixels[0], len(edges))
        worst = max(abs(p[c] - face[c]) for p in edges for c in range(3))
        assert worst <= 3, (worst, face, edges[:4])
        for name in ("opaque.jpg", "linear.exr"):
            head = s.save(os.path.join(folder, name))[:4]
            assert head == (b"\xff\xd8\xff\xe0" if name.endswith("jpg") else b"\x76\x2f\x31\x01"), (name, head)
        print("a hidden background stays transparent, with straight colour at the edges")
        wall = s.picture(s.call("viewport", camera="/Near", clear=[0, 0, 0, 0])["rev"])
        assert set(wall[3::4]) == {255} and len(set(wall)) > 16, "the wall does not fill the picture"
        rc, err = s.end()
        assert rc == 0, (rc, err[-2000:])
        # The same for the frames of an app that multiplies the colours itself.
        s = Session(os.path.abspath(args.host), scene, "--hvp-alpha", "straight")
        frame = s.picture(s.call("viewport", camera="/Cam", clear=[0, 0, 0, 0])["rev"])
        pixels = [tuple(frame[i:i + 4]) for i in range(0, len(frame), 4)]
        face = pixels[len(pixels) // 2 + 32]
        edges = [p for p in pixels if 64 <= p[3] < 255]
        assert face[3] == 255 and pixels[0] == (0, 0, 0, 0) and edges, (face, pixels[0], len(edges))
        worst = max(abs(p[c] - face[c]) for p in edges for c in range(3))
        assert worst <= 3, (worst, face, edges[:4])
        print("frames with straight alpha have the colour of the face at its edges")
        assert s.picture(s.call("viewport", camera="/Near")["rev"]) == wall, "an opaque picture changes"
        print("an opaque picture stays the same")
        rc, err = s.end()
        assert rc == 0, (rc, err[-2000:])
    print("settings: the scene's /Render/Settings stays out, the app's values arrive and go")
    return 0


if __name__ == "__main__":
    sys.exit(main())
