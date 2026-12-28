#!/usr/bin/env python3
"""Checks that PlatformIO (library.json) and ESP-IDF (CMakeLists.txt) build the
same source files.

SPDX-License-Identifier: MIT
"""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def cmake_sources():
    """The files in the lists that idf_component_register(SRCS ...) names."""
    text = re.sub(r"#.*", "", (ROOT / "CMakeLists.txt").read_text())
    source_lists = re.search(r"idf_component_register\(\s*SRCS(.*?)INCLUDE_DIRS", text, re.S).group(1)
    sources = set()
    for entry in source_lists.split():
        list_match = re.fullmatch(r"\$\{(\w+)\}", entry)
        if not list_match:
            sys.exit(f"CMakeLists.txt: SRCS may only name lists, not {entry}")
        list_name = list_match.group(1)
        sources.update(re.search(rf"set\({list_name}\s(.*?)\)", text, re.S).group(1).split())
    return sources


def platformio_sources():
    """The source files that library.json's srcFilter selects."""
    build = json.loads((ROOT / "library.json").read_text())["build"]
    source_dir = ROOT / build["srcDir"]
    sources = set()
    for rule in build["srcFilter"]:
        pattern = re.fullmatch(r"\+<(.*)>", rule).group(1)
        matches = {path.resolve().relative_to(ROOT).as_posix() for path in source_dir.glob(pattern)}
        if not matches:
            sys.exit(f"library.json: {rule} matches no file")
        sources |= matches
    return sources


def main():
    cmake, platformio = cmake_sources(), platformio_sources()
    for path in sorted(cmake - platformio):
        print(f"only in CMakeLists.txt: {path}")
    for path in sorted(platformio - cmake):
        print(f"only in library.json: {path}")
    if not cmake or cmake != platformio:
        sys.exit(1)
    print(f"library.json and CMakeLists.txt build the same {len(cmake)} files")


if __name__ == "__main__":
    main()
