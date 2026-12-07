#!/usr/bin/env python3
"""Validate a JSON schema and embed its UTF-8 bytes in a C string header."""

import argparse
import json
import re
from pathlib import Path


# Note:.agents/notes/implemented/process/2026-12-07-ci-bazel-pin-and-plugin-tooling.md
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--symbol", required=True)
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", args.symbol):
        parser.error("--symbol must be a C identifier")
    data = json.dumps(
        json.loads(args.input.read_text(encoding="utf-8")),
        ensure_ascii=False, separators=(",", ":"), allow_nan=False,
    ).encode("utf-8")
    # Three-digit octal escapes cannot swallow a following hex digit, form a
    # trigraph, or require compiler-specific Unicode escape support.
    lines = ['    "' + "".join(f"\\{byte:03o}" for byte in data[i:i + 48]) + '"'
             for i in range(0, len(data), 48)]
    guard = "ILLUMINATOR_GENERATED_" + args.symbol.upper() + "_H_"
    args.output.write_text(
        f"/* Generated from JSON; do not edit. */\n#ifndef {guard}\n#define {guard}\n"
        f"static const char {args.symbol}[] =\n" + "\n".join(lines) + ";\n#endif\n",
        encoding="ascii",
    )


if __name__ == "__main__":
    main()
