#!/usr/bin/env python3
"""Check the patch series order against the dependencies declared in it.

Every line of scripts/patch-order.txt is one patch; an optional trailing
`# needs: a, b` names the earlier patches this one was built on top of.  Two
patches that touch the same file are not necessarily dependent (one may only
add a line far from the other's hunk), so overlap alone is reported as an
undeclared dependency rather than an error of its own: the fix is to declare
it, and a declaration that points forwards or at a missing patch is a hard
error.  That way reordering the series fails with the file that would break.

Exit code 0 when the series is consistent, 1 otherwise.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ORDER = ROOT / "scripts/patch-order.txt"
PATCHES = ROOT / "kernel" / "patches"


def parse(order_file: Path):
    order = []
    needs = {}
    for no, line in enumerate(order_file.read_text(encoding="utf-8").splitlines(), 1):
        body, _, comment = line.partition("#")
        name = body.strip()
        if not name:
            continue
        order.append(name)
        m = re.search(r"needs:\s*(.*)", comment)
        if m:
            needs[name] = [x.strip() for x in m.group(1).split(",") if x.strip()]
    return order, needs


def touched(patch: Path):
    return re.findall(r"^diff --git a/(\S+) b/\S+", patch.read_text(encoding="utf-8", errors="replace"), re.M)


def main() -> int:
    if not ORDER.is_file():
        print(f"missing {ORDER}", file=sys.stderr)
        return 1
    order, needs = parse(ORDER)
    pos = {name: i for i, name in enumerate(order)}
    fail = 0

    for name, deps in needs.items():
        for dep in deps:
            if dep not in pos:
                print(f"FAIL: {name} declares needs: {dep}, which is not in patch-order.txt", file=sys.stderr)
                fail = 1
            elif pos[dep] >= pos[name]:
                print(f"FAIL: {name} (line {pos[name] + 1}) needs {dep} (line {pos[dep] + 1}), "
                      f"but it comes first", file=sys.stderr)
                fail = 1

    first_seen = {}
    for name in order:
        patch = PATCHES / name
        if not patch.is_file():
            continue
        for f in touched(patch):
            if f in first_seen and first_seen[f] != name:
                owner = first_seen[f]
                declared = needs.get(name, [])
                if owner not in declared:
                    print(f"FAIL: {name} touches {f}, already touched by {owner}, "
                          f"but does not declare `# needs: {owner}`", file=sys.stderr)
                    fail = 1
            else:
                first_seen.setdefault(f, name)

    if not fail:
        print(f"OK   {len(order)} patches, {sum(len(v) for v in needs.values())} declared dependencies")
    return 1 if fail else 0


if __name__ == "__main__":
    sys.exit(main())