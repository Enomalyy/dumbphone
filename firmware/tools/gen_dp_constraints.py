#!/usr/bin/env python3
"""gen_dp_constraints.py — generate dp_constraints.h from docs/constraints.json.

Single source of truth (roadmap Rule 3): every hard ceiling the C code tests
against lives in docs/constraints.json. This header is generated at CMake
configure time so no test or source file hardcodes a number from that file.

Usage: gen_dp_constraints.py <constraints.json> <output.h>
"""
import json
import sys


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: gen_dp_constraints.py <constraints.json> <output.h>", file=sys.stderr)
        return 2
    src, out = sys.argv[1], sys.argv[2]
    with open(src, "r", encoding="utf-8") as f:
        data = json.load(f)
    with open(out, "w", encoding="utf-8") as f:
        f.write("/* GENERATED from docs/constraints.json by tools/gen_dp_constraints.py\n")
        f.write(" * — do not edit by hand; edit docs/constraints.json and re-configure. */\n")
        f.write("#ifndef DP_CONSTRAINTS_H\n#define DP_CONSTRAINTS_H\n\n")
        for key, entry in data.items():
            if key.startswith("$"):
                continue
            if not isinstance(entry, dict) or "value" not in entry:
                print(f"gen_dp_constraints: skipping non-ceiling entry {key!r}", file=sys.stderr)
                continue
            macro = "DP_CONSTRAINT_" + key.upper().replace("-", "_")
            f.write(f"#define {macro} {entry['value']}u  /* {entry.get('rationale', '')[:120]} */\n")
        f.write("\n#endif  /* DP_CONSTRAINTS_H */\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
