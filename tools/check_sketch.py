"""Syntax-check the sketch with a real compiler command, without a full build.

`arduino-cli compile` is the authority (see VERIFICATION.md), but it takes minutes and
needs write access outside the workspace for the toolchain's own runtime. This is the
quick check: it replays the compiler flags out of a previous build's
compile_commands.json against the *current* .ino, which is what the generated .cpp is:
"#include <Arduino.h>" + a #line directive + the .ino verbatim.

It reports RC = 0 and nothing else when the sketch is clean, and names the line when it
is not - which is the point: a large edit that drops a brace shows up in seconds.

    python tools/check_sketch.py [--warnings]

--warnings drops the recipe's -w so the compiler's own diagnostics are surfaced. Note
that the serialised recipe is relative to the build directory it came from, so this
script only works while that build directory still exists: run --clean builds with
--build-path .build-check, and re-run a normal compile if it has been removed.
"""

import argparse
import glob
import json
import os
import subprocess
import sys

# tools/ -> sketch root
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Build directories that may carry a compile_commands.json, best first.
BUILD_CANDIDATES = (".build-check", "build")
# Object name the flags were recorded for; matched by suffix.
SKETCH_OBJECT_SUFFIX = ".ino.cpp"


def find_build_dir(explicit=None):
    candidates = [explicit] if explicit else list(BUILD_CANDIDATES)
    for name in candidates:
        if not name:
            continue
        path = name if os.path.isabs(name) else os.path.join(ROOT, name)
        db = os.path.join(path, "compile_commands.json")
        if os.path.isfile(db):
            return path, db
    return None, None


def find_sketch():
    inos = sorted(glob.glob(os.path.join(ROOT, "*.ino")))
    if len(inos) != 1:
        raise SystemExit(
            "expected exactly one .ino in %s, found %d: %s"
            % (ROOT, len(inos), ", ".join(os.path.basename(p) for p in inos))
        )
    return inos[0]


def find_entry(db):
    with open(db, encoding="utf-8") as fh:
        entries = json.load(fh)
    matches = [e for e in entries if e["file"].endswith(SKETCH_OBJECT_SUFFIX)]
    if len(matches) != 1:
        raise SystemExit(
            "compile_commands.json has %d entries ending in %r, expected 1"
            % (len(matches), SKETCH_OBJECT_SUFFIX)
        )
    return matches[0]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--warnings", action="store_true",
                        help="do not pass -w, so compiler warnings are printed")
    parser.add_argument("--build-path", default=None,
                        help="build directory holding compile_commands.json")
    args = parser.parse_args()

    build_dir, db = find_build_dir(args.build_path)
    if build_dir is None:
        raise SystemExit(
            "no compile_commands.json found in %s - run a build first:\n"
            "  arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=min_spiffs "
            '--build-path .build-check "%s"' % (", ".join(BUILD_CANDIDATES), ROOT)
        )
    ino = find_sketch()
    entry = find_entry(db)

    check_cpp = os.path.join(build_dir, "sketch_check.cpp")
    with open(ino, encoding="utf-8") as fh:
        sketch = fh.read()
    with open(check_cpp, "w", encoding="utf-8") as fh:
        fh.write("#include <Arduino.h>\n")
        fh.write('#line 1 "%s"\n' % ino.replace("\\", "\\\\"))
        fh.write(sketch)
    print("sketch: %s (%d bytes) -> %s" % (os.path.basename(ino), len(sketch), check_cpp))

    # Point the recorded command at that file and syntax-check only, so no object file
    # is written and the check stays inside the workspace.
    flags = list(entry["arguments"])
    src = [i for i, a in enumerate(flags) if a.endswith(SKETCH_OBJECT_SUFFIX)]
    if len(src) != 1:
        raise SystemExit("expected one source argument, found %d" % len(src))
    flags[src[0]] = check_cpp
    out = flags.index("-o")
    del flags[out : out + 2]
    flags.insert(1, "-fsyntax-only")
    flags = [a for a in flags if a != "-MMD"]
    if args.warnings:
        flags = [a for a in flags if a != "-w"]

    proc = subprocess.run(flags, cwd=entry["directory"], capture_output=True, text=True)
    sys.stdout.write(proc.stdout)
    sys.stderr.write(proc.stderr)
    print("RC =", proc.returncode)
    return proc.returncode


if __name__ == "__main__":
    raise SystemExit(main())
