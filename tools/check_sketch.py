"""Syntax-check the sketch with the exact command the Arduino IDE used.

The Arduino IDE's bundled arduino-cli cannot run here (its PyInstaller bootloader
fails to extract VCRUNTIME140.dll), but that build left a compile_commands.json in
the IDE build cache. This reuses its flags against the *current* .ino, which is what
the generated .cpp is: "#include <Arduino.h>" + a #line directive + the .ino verbatim.
"""

import json
import os
import subprocess
import sys

INO = r"C:\Users\CHURCH\Documents\Arduino\bluetooth_dsp_ir__1_\bluetooth_dsp_ir__1_.ino"
CACHE = os.path.join(
    os.environ["LOCALAPPDATA"], "arduino", "sketches", "08E91882EABCAAAA56F1D0C45EE6F10D"
)
CHECK_CPP = r"C:\Users\CHURCH\Documents\Arduino\bluetooth_dsp_ir__1_\.build_verify\sketch_check.cpp"


def main() -> int:
    with open(os.path.join(CACHE, "compile_commands.json"), encoding="utf-8") as fh:
        db = json.load(fh)
    entry = [e for e in db if e["file"].endswith("bluetooth_dsp_ir__1_.ino.cpp")][0]
    args = list(entry["arguments"])

    # Reconstruct the translation unit the IDE would generate for the current sketch.
    with open(INO, encoding="utf-8") as fh:
        sketch = fh.read()
    with open(CHECK_CPP, "w", encoding="utf-8") as fh:
        fh.write("#include <Arduino.h>\n")
        fh.write('#line 1 "%s"\n' % INO.replace("\\", "\\\\"))
        fh.write(sketch)
    print("wrote", CHECK_CPP, os.path.getsize(CHECK_CPP), "bytes")

    # Point the command at that file and syntax-check only (no object file, so nothing
    # is written outside the workspace).
    src = [i for i, a in enumerate(args) if a.endswith("bluetooth_dsp_ir__1_.ino.cpp")]
    assert len(src) == 1, src
    args[src[0]] = CHECK_CPP
    out = args.index("-o")
    del args[out : out + 2]
    args.insert(1, "-fsyntax-only")
    args = [a for a in args if a != "-MMD"]
    if "--warnings" in sys.argv:
        # the IDE recipe passes -w, so warnings are never surfaced by a normal build
        args = [a for a in args if a != "-w"]

    print("command:", " ".join(args[:1]), "...")
    proc = subprocess.run(args, cwd=entry["directory"], capture_output=True, text=True)
    sys.stdout.write(proc.stdout)
    sys.stderr.write(proc.stderr)
    print("RC =", proc.returncode)
    return proc.returncode


if __name__ == "__main__":
    raise SystemExit(main())
