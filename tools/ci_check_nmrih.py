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
        "PickupCheck": {"windows": "19", "windows64": "19"},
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


if __name__ == "__main__":
    check_english()
    check_gamedata()
    if errors:
        print("FAILED:")
        for e in errors[:50]:
            print("  - %s" % e)
        sys.exit(1)
    print("NMRiH support validation PASSED.")
