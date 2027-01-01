"""Run in a fresh directory. Reads a caller-supplied CS shader only if requested."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument("bin", type=Path, help="directory containing lab_*.exe")
parser.add_argument("out", type=Path, help="new directory for test outputs")
parser.add_argument("--shader", type=Path, help="local ShadowUpdate.cs.hlsl")
args = parser.parse_args()
spec = json.loads(Path(__file__).with_name("expected.json").read_text("utf8"))
tests = spec["synthetic"]
args.out.mkdir()
env = dict(os.environ, SNAN_ATLAS_WARP="1", SNAN_TEST_D3D11_WARP="1")
for key in ("SNAN_ADAPTER", "SNAN_TEST_D3D11_HW"):
    env.pop(key, None)

def require(ok, message):
    if not ok:
        raise RuntimeError(message)

def run(log, tool, *params, status=0):
    exe = args.bin.resolve() / ("lab_" + tool + ".exe")
    r = subprocess.run([exe, *params], cwd=args.out, env=env, timeout=180,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    (args.out / (log + ".log")).write_bytes(r.stdout)
    require(r.returncode == status, "unexpected return code in " + log)
    return r.stdout.decode("utf8", "replace")

for test in ("binding", "noise"):
    output = run(test, test)
    require(all(line in output for line in tests[test]) and "PASS" in output, test)
    print("PASS", test)

if args.shader:
    cs = spec["cs"]
    shader = args.shader.read_bytes().replace(b"\r\n", b"\n")
    blob = hashlib.sha1(b"blob %d\0" % len(shader) + shader).hexdigest()
    require(blob == cs["blob"], "wrong CS shader revision")

spec = tests["height"]
w, h = spec["width"], spec["height"]
for mode, name in spec["filename"].items():
    run(mode, "height", "synthetic", "Probe", mode, mode)
    path = args.out / mode / name
    raw = path.read_bytes()
    require(raw[:4] == b"DDS " and struct.unpack_from("<II", raw, 12) == (h, w), "bad dimensions")
    require(len(raw) == 128 + w*h*2, "wrong byte count")
    for j in range(h):
        for i in range(w):
            z = struct.unpack_from("<H", raw, 128 + 2*(j*w+i))[0] - 32767
            require(z == 3*(i-64) + 7*(95-j) - 400, f"height mismatch at {i},{j}")
    run(mode+"-duplicate", "height", "synthetic", "Probe", mode, mode, status=1)
    require(path.read_bytes() == raw, "overwrote output")
    print("PASS", mode, "DDS, every sample and duplicate-output refusal")
    if args.shader:
        for case in ("ramp", "ridge"):
            # A ridge at column 100 casts across the 128-thread dispatch boundary.
            file = path
            if case == "ridge":
                folder = args.out / (mode+"-ridge")
                folder.mkdir()
                file = folder / name
                edited = bytearray(raw)
                for j in range(h):
                    struct.pack_into("<H", edited, 128 + 2*(j*w+100), 32767+550)
                file.write_bytes(edited)
            output = run(mode+"-"+case, "validate", file.resolve(), args.shader.resolve())
            for kind, bound in spec["maximum_error_in_output_codes"].items():
                m = re.search(kind+r" channels=(\d+) raised=(\d+) maxCodeError=(\d+) failures=(\d+)", output)
                require(m, "missing " + kind)
                n, raised, error, bad = map(int, m.groups())
                require(n == 2*w*h and error <= bound and bad == 0, "shader mismatch")
                if case == "ridge" and kind == "sweep":
                    require(raised > 0, "missing shadow")
            print("PASS", mode, case, "WARP")
if not args.shader:
    print("SKIP WARP height shader checks. Use --shader with the pinned CS source.")
