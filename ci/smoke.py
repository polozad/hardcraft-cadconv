"""Smoke the freshly built converter: it must SPEAK and it must WRITE.

    python ci/smoke.py <executable> <fixture.stp>

Two failures this catches that "it compiled" does not:

  * a binary whose `--protocol` handshake drifts from what a consumer expects —
    the addon compares that number on strict equality and refuses a mismatch, so
    a silent drift here reaches a user as «CAD converter protocol N, expects M»;
  * a binary that writes the glb and quietly drops a sidecar, or writes a sidecar
    missing an optional block. Optional keys are the dangerous shape: a consumer
    degrades when one is absent (by design), which means a REGRESSION looks
    exactly like an older build. So the presence of each block is asserted here,
    where the exe that just came off the compiler is the thing being questioned.

The fixture is an OCCT-generated synthetic part (15 faces, 3 clone groups, one
periodic seam, three solids) — deliberately not anyone's real model.

`smoke_no2d.stp` beside it is a second synthetic part, written without 2D trim
curves. The converter projects those on all cores, and only such a file makes it:
the first fixture carries its curves. The part is converted on every core and on
one thread; the outputs must be the same bytes, taken from the parallel pass.
"""
import json
import math
import os
import re
import shutil
import subprocess
import sys

ANALYTIC = {"plane", "cylinder", "cone", "sphere", "torus"}
FACES, CLONES, SEAMS, BLOCKS = 15, 3, 1, [6, 6, 3]


def die(msg):
    print("SMOKE FAIL: %s" % msg)
    raise SystemExit(1)


def threads(exe, step):
    """The curves projected ahead: used, and the same whatever the thread count."""
    out = {}
    for n in ("", "2", "1"):
        env = dict(os.environ, HC_CADCONV_THREADS=n, HC_CADCONV_DEBUG="1")
        glb = "smoke_no2d.glb"
        run = subprocess.run([exe, step, glb, "0.1", "20", "1", "1"],
                             capture_output=True, text=True, env=env, timeout=300)
        if run.returncode != 0:
            die("no 2D curves, threads %r: exited %d: %s"
                % (n, run.returncode, run.stderr[-400:]))
        used = sum(int(m) for m in re.findall(r"repair: (\d+) projection", run.stdout))
        if used < 50:
            die("no 2D curves, threads %r: %d projection(s) came from the parallel "
                "pass, expected 50 or more" % (n, used))
        got = []
        for ext in ("", ".oracle.json", ".uv.json", ".parts.json"):
            with open(glb + ext, "rb") as fh:
                got.append(fh.read())
        out[n] = got
    if out[""] != out["1"] or out["2"] != out["1"]:
        die("no 2D curves: the output depends on the number of threads")
    print("threads ok: %d projections made ahead; all cores = 2 threads = 1" % used)


def whole_files(exe, step):
    """No output is ever half written under its final name: the files are made
    under temp names, a second run replaces the first one's in place, and no temp
    is left, neither by a good run nor by one that cannot write its glb."""
    glb = "smoke_twice.glb"
    for _ in range(2):
        if subprocess.run([exe, step, glb, "0.1", "20", "1"],
                          capture_output=True).returncode != 0:
            die("a second run over its own output failed")
    os.makedirs("smoke_folder.glb", exist_ok=True)
    if subprocess.run([exe, step, "smoke_folder.glb", "0.1", "20", "1"],
                      capture_output=True).returncode != 1:
        die("a glb that cannot be placed must exit 1")
    left = [f for f in os.listdir(".") if f.startswith("smoke_") and ".tmp" in f]
    if left:
        die("temp files left behind: %s" % left)
    print("whole files ok: replaced in place, no temp left")


def any_letters(exe, step):
    """A path in any alphabet: the STEP file, the output and their folder. Windows
    gives a program its arguments in a code page, and OCCT reads them as UTF-8."""
    for name in ("d\u00e9tail", "\u0434\u0435\u0442\u0430\u043b\u044c",
                 "\u90e8\u54c1", "a \u0434\u00e9\u54c1 b"):
        folder = "smoke_" + name
        os.makedirs(folder, exist_ok=True)
        src = os.path.join(folder, name + ".stp")
        glb = os.path.join(folder, name + ".glb")
        shutil.copyfile(step, src)
        run = subprocess.run([exe, src, glb, "0.1", "20", "1"], capture_output=True)
        if run.returncode != 0:
            die("path %s: exited %d: %s" % (ascii(src), run.returncode, run.stderr[-400:]))
        for ext in ("", ".oracle.json", ".uv.json", ".parts.json"):
            with open(glb + ext, "rb") as a, open("smoke_out.glb" + ext, "rb") as b:
                if a.read() != b.read():
                    die("path %s: %s differs from the plain path's" % (ascii(src), ext or ".glb"))
    print("paths ok: latin with accents, cyrillic, japanese, mixed with spaces")


def main():
    if len(sys.argv) != 3:
        die("usage: smoke.py <executable> <fixture.stp>")
    exe, step = sys.argv[1], sys.argv[2]
    if not os.path.isfile(exe):
        die("no executable at %s" % exe)

    out = subprocess.run([exe, "--protocol"], capture_output=True, text=True)
    if out.returncode != 0:
        die("--protocol exited %d: %s" % (out.returncode, out.stderr[-400:]))
    try:
        hs = json.loads(out.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        die("--protocol answered no json: %r" % out.stdout[-200:])
    for k in ("protocol", "impl", "occt"):
        if k not in hs:
            die("handshake has no %r: %s" % (k, hs))
    # CAPS: a consumer treats an absent list as UNKNOWN and keeps probing, so a
    # build that silently stopped announcing would look like an old one rather
    # than like a defect. Assert it here, where the exe is the thing in question.
    caps = hs.get("caps")
    if not isinstance(caps, list) or not caps:
        die("handshake announces no capability list: %s" % hs)
    for want in ("placement", "uv", "parts", "seams", "eids"):
        if want not in caps:
            die("capability %r is not announced: %s" % (want, caps))
    print("handshake ok: protocol %s (%s, OCCT %s), caps %s"
          % (hs["protocol"], hs["impl"], hs["occt"], ",".join(caps)))

    glb = "smoke_out.glb"
    run = subprocess.run([exe, step, glb, "0.1", "20", "1"],
                         capture_output=True, text=True)
    if run.returncode != 0:
        die("conversion exited %d: %s" % (run.returncode, run.stderr[-400:]))
    for f in (glb, glb + ".oracle.json", glb + ".uv.json", glb + ".parts.json"):
        if not (os.path.isfile(f) and os.path.getsize(f)):
            die("missing or empty: %s" % f)

    with open(glb + ".oracle.json", "r", encoding="utf-8") as fh:
        orc = json.load(fh)
    with open(glb + ".uv.json", "r", encoding="utf-8") as fh:
        uv = json.load(fh)
    with open(glb + ".parts.json", "r", encoding="utf-8") as fh:
        parts = json.load(fh)

    if len(orc.get("faces", [])) != FACES:
        die("faces %d, expected %d" % (len(orc.get("faces", [])), FACES))
    if len(orc.get("clones", [])) != CLONES:
        die("clone groups %d, expected %d" % (len(orc.get("clones", [])), CLONES))
    if len(orc.get("seams", [])) != SEAMS:
        die("seams %d, expected %d" % (len(orc.get("seams", [])), SEAMS))
    if [p["n"] for p in parts.get("parts", [])] != BLOCKS:
        die("blocks %s, expected %s" % ([p["n"] for p in parts["parts"]], BLOCKS))
    if len(uv.get("faces", [])) != FACES:
        die("uv records %d, expected %d" % (len(uv.get("faces", [])), FACES))

    # the analytic PLACEMENT block: optional by protocol, mandatory by build
    an = [f for f in orc["faces"] if f["s"] in ANALYTIC]
    if not an:
        die("fixture holds no analytic face — the block cannot be proven")
    for i, f in enumerate(orc["faces"]):
        if f["s"] not in ANALYTIC:
            continue
        g = f.get("g") or {}
        missing = [k for k in ("o", "d", "x") if k not in g]
        if missing:
            die("face %d (%s) has no %s in its placement" % (i, f["s"], missing))
        for k in ("d", "x"):
            n = math.sqrt(sum(c * c for c in g[k]))
            if abs(n - 1.0) > 1e-9:
                die("face %d: %s is not unit (|%s| = %.17g)" % (i, k, k, n))
        dot = sum(a * b for a, b in zip(g["d"], g["x"]))
        if abs(dot) > 1e-9:
            die("face %d: d and x are not orthogonal (dot = %.3g)" % (i, dot))
        if f["s"] == "cylinder" and abs(g.get("rmaj", -1) - f.get("r", -2)) > 1e-12:
            die("face %d: rmaj %r != r %r" % (i, g.get("rmaj"), f.get("r")))

    print("smoke ok: %d faces, %d clone groups, %d seam(s), blocks %s, "
          "%d analytic faces carry a full placement"
          % (FACES, CLONES, SEAMS, BLOCKS, len(an)))
    whole_files(exe, step)
    any_letters(exe, step)
    threads(exe, os.path.join(os.path.dirname(step), "smoke_no2d.stp"))


if __name__ == "__main__":
    main()
