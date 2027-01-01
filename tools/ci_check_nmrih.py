#!/usr/bin/env python3
"""Validate the NMRiH support branch: English-only sources and gamedata integrity."""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CJK = re.compile(r"[\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff\uff00-\uffef]")

PATHS = [
    "extension/bot/nmrih",
    "extension/mods/nmrih",
    "configs/nmrih",
    "data/nmrih",
    "gamedata/navbot.games/game.nmrih.txt",
    "docs/NMRIH.md",
    "tools/ci_check_nmrih.py",
    ".github/workflows/nmrih-ci.yml",
]
EXTENSIONS = {".h", ".cpp", ".sp", ".cfg", ".txt", ".obj", ".md", ".yml", ".yaml", ".ini"}

errors = []


def check_english():
    checked = 0
    for rel in PATHS:
        full = os.path.join(ROOT, rel)
        files = []
        if os.path.isdir(full):
            for dirpath, _, filenames in os.walk(full):
                for fn in filenames:
                    if os.path.splitext(fn)[1].lower() in EXTENSIONS:
                        files.append(os.path.join(dirpath, fn))
        elif os.path.isfile(full):
            files.append(full)
        else:
            errors.append("missing NMRiH path: %s" % rel)
            continue
        for path in files:
            checked += 1
            with open(path, "rb") as f:
                data = f.read()
            text = data.decode("utf-8", "replace")
            for lineno, line in enumerate(text.splitlines(), 1):
                if CJK.search(line):
                    errors.append("non-English text %s:%d" % (os.path.relpath(path, ROOT), lineno))
    print("Checked %d NMRiH support file(s) for English-only content." % checked)


def check_gamedata():
    path = os.path.join(ROOT, "gamedata/navbot.games/game.nmrih.txt")
    if not os.path.isfile(path):
        return
    text = open(path, "r", encoding="utf-8").read()
    # Strip /* ... */ and // ... comments before brace balance.
    clean = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    clean = re.sub(r"//[^\n]*", "", clean)
    if clean.count("{") != clean.count("}"):
        errors.append("gamedata/navbot.games/game.nmrih.txt: unbalanced braces")

    required = {
        "PhysicsSimulate": {"windows": "112", "windows64": "112", "linux": "113", "linux64": "113"},
        "Spawn": {"windows": "24", "windows64": "24", "linux": "25", "linux64": "25"},
        "Weapon_Switch": {"windows": "275", "windows64": "275", "linux": "276", "linux64": "276"},
        "GiveNamedItem": {"windows": "424", "windows64": "424", "linux": "425", "linux64": "425"},
        "AcceptInput": {"windows": "38", "windows64": "38", "linux": "39", "linux64": "39"},
        "StartUsing": {"windows": "104", "windows64": "104", "linux": "105", "linux64": "105"},
    }
    for key, platforms in required.items():
        m = re.search(r'"%s"\s*\{([^}]*)\}' % re.escape(key), clean)
        if not m:
            errors.append("gamedata missing vtable slot key: %s" % key)
            continue
        body = m.group(1)
        for plat, val in platforms.items():
            if not re.search(r'"%s"\s+"%s"' % (plat, val), body):
                errors.append("gamedata %s missing %s=%s" % (key, plat, val))
    print("Validated NMRiH gamedata keys and platform vtable slots.")


VALID_OBJ_KINDS = {"USE", "BREAK", "BURN", "CARRY", "MOVETO", "DEFEND", "ESCAPE"}


def check_objtables():
    obj_dir = os.path.join(ROOT, "data", "nmrih")
    if not os.path.isdir(obj_dir):
        return
    checked = 0
    for fn in sorted(os.listdir(obj_dir)):
        if not fn.endswith(".obj"):
            continue
        path = os.path.join(obj_dir, fn)
        checked += 1
        try:
            text = open(path, "r", encoding="utf-8").read()
        except Exception as e:
            errors.append("cannot read %s: %s" % (fn, e))
            continue
        # basic schema checks
        if '"schema"' not in text:
            errors.append("%s: missing schema field" % fn)
            continue
        m = re.search(r'"schema"\s+"([^"]+)"', text)
        if not m or m.group(1) != "1":
            errors.append("%s: schema must be 1 (got %s)" % (fn, m.group(1) if m else None))
        m = re.search(r'"map"\s+"([^"]+)"', text)
        expected_map = fn.replace(".obj", "")
        if not m or m.group(1) != expected_map:
            errors.append("%s: map field %s != %s" % (fn, m.group(1) if m else None, expected_map))
        # kind validation
        for km in re.finditer(r'"kind"\s+"([^"]+)"', text):
            if km.group(1) not in VALID_OBJ_KINDS:
                errors.append("%s: invalid kind %s" % (fn, km.group(1)))
        # goal/radius presence (nms_ survival maps may omit these)
        if not fn.startswith("nms_"):
            if '"goal"' not in text:
                errors.append("%s: missing goal field" % fn)
            if '"radius"' not in text:
                errors.append("%s: missing radius field" % fn)
    print("Validated %d .obj table(s) (schema/map/kind/goal/radius)." % checked)


def check_navmesh():
    navdir = os.environ.get("NMRIH_NAVDIR",
                            r"D:\\nmrih\\nmrih\\addons\\sourcemod\\data\\navbot\\nmrih")
    if not os.path.isdir(navdir):
        print("NavMesh check skipped: nav dir not found (%s)" % navdir)
        return
    script = os.path.join(ROOT, "..", "tools", "navgen", "navmesh_check.py")
    if not os.path.isfile(script):
        script = r"C:\\nbwork\\tools\\navgen\\navmesh_check.py"
    if not os.path.isfile(script):
        print("NavMesh check skipped: navmesh_check.py not found")
        return
    import subprocess
    checked = 0
    goal_warnings = []
    for fn in sorted(os.listdir(navdir)):
        if not fn.endswith(".smnav"):
            continue
        if not fn.startswith("nmo_"):
            continue
        mapname = fn.replace(".smnav", "")
        checked += 1
        try:
            r = subprocess.run([sys.executable, script, mapname],
                               capture_output=True, text=True, timeout=120)
            out = r.stdout + r.stderr
            m = re.search(r"NAVCHECK\s+(\S+)\s+(PASS|FAIL)", out)
            if not m:
                errors.append("navmesh_check: no verdict for %s" % mapname)
                continue
            if m.group(2) != "PASS":
                errors.append("navmesh_check: %s FAIL" % mapname)
            # Objective goal coverage is a proxy (see navmesh_check verdict notes);
            # surface uncovered-goal warnings without failing the build.
            for wl in out.splitlines():
                if wl.startswith("GOALWARN"):
                    goal_warnings.append(wl)
        except Exception as e:
            errors.append("navmesh_check error for %s: %s" % (mapname, e))
    print("Validated %d navmesh file(s) (NAVCHECK PASS)." % checked)
    for wl in goal_warnings:
        print("  " + wl)


if __name__ == "__main__":
    check_english()
    check_gamedata()
    check_objtables()
    check_navmesh()
    if errors:
        print("FAILED:")
        for e in errors[:50]:
            print("  - %s" % e)
        sys.exit(1)
    print("NMRiH support validation PASSED.")
