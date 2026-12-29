#!/usr/bin/env python3
"""Move a packaged browser to the internal storage, for devices without an SD card.

Usage: relocate.py <WPE folder>

The binaries hold the absolute path of the browser's folder (program interpreter, rpath, WebKit's
helper processes). /mnt/UDISK//Apps/WPE is as long as /mnt/SDCARD/Apps/WPE, so the path can be
replaced in place: nothing has to be rebuilt.
"""
import pathlib
import sys

OLD = b"/mnt/SDCARD/Apps/WPE"
NEW = b"/mnt/UDISK//Apps/WPE"
assert len(OLD) == len(NEW)

if len(sys.argv) != 2 or not (pathlib.Path(sys.argv[1]) / "bin/wpe-tsp").is_file():
    sys.exit(__doc__)

changed = 0
for path in sorted(pathlib.Path(sys.argv[1]).rglob("*")):
    if not path.is_file():
        continue
    data = path.read_bytes()
    if data[:4] == b"\x7fELF" and OLD in data:
        path.write_bytes(data.replace(OLD, NEW))
        changed += 1
print(f"{changed} files now expect the browser in {NEW.decode()}")
