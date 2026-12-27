#!/usr/bin/env python3
"""Fills in the instructions XenonRecomp does not implement.

XenonRecomp emits only a `// <instruction>` comment for an instruction it does
not know, which silently skips it. This copies its output from one directory to
another, inserting a call to the matching function of host/ppc_extra_ops.h after
each such comment. Files whose content did not change are left alone, so they
are not rebuilt. Fails if an unimplemented instruction is not handled.

Usage: patch_recompiled.py <raw-dir> <out-dir> <recompile.log>
"""

import re
import sys
from collections import Counter
from pathlib import Path

VECTOR = {
    "vslh", "vsrh", "vsrah", "vsrab", "vrlh", "vsubshs", "vaddsbs", "vaddsws", "vsububm", "vmaxsh",
    "vminsh", "vavguh", "vandc", "vcmpequh", "vcmpgtsh", "vcmpgtsw", "vpkswss", "vpkswus", "vpkshss",
    "vpkuhus", "vspltish", "vsel128", "vctuxs", "vcfpuxws128",
}
CR_LOGICAL = {"cror": "{a} | {b}", "crorc": "{a} | !{b}"}
COMMENT = re.compile(r"^\t// ([a-z0-9]+)(\.?) (\S+)\s*$")


def cr_bit(text):
    """'4*cr6+eq' or 'eq' (cr0) to the context field."""
    field, _, bit = text.rpartition("+")
    return f"ctx.cr{field[4:] if field else 0}.{bit}"


def translate(name, dot, operands):
    ops = operands.split(",")
    if name in VECTOR:
        args = [f"ctx.{o}" if o.startswith("v") else o for o in ops]
        code = f"\tPPC_{name}({', '.join(args)});\n"
        if dot:
            code += f"\tPPC_VectorCompareCR(ctx.cr6, {args[0]});\n"
        return code
    if name in ("mulhd", "mulhdu"):
        return f"\tctx.{ops[0]}.u64 = PPC_{name}(ctx.{ops[1]}.u64, ctx.{ops[2]}.u64);\n"
    if name in CR_LOGICAL:
        d, a, b = map(cr_bit, ops)
        return f"\t{d} = {CR_LOGICAL[name].format(a=a, b=b)};\n"
    return None


def main():
    raw_dir, out_dir, log = map(Path, sys.argv[1:4])
    expected = Counter(re.findall(r"^Unrecognized instruction at 0x[0-9A-F]+: (\S+)", log.read_text(), re.M))
    missing_cr = set(re.findall(r"^(\S+) at [0-9A-F]+ has RC bit enabled but no comparison", log.read_text(), re.M))

    done = Counter()
    out_dir.mkdir(parents=True, exist_ok=True)
    for raw in sorted(raw_dir.iterdir()):
        lines = raw.read_text().splitlines(keepends=True)
        result = []
        for i, line in enumerate(lines):
            m = COMMENT.match(line)
            result.append(line)
            if not m:
                continue
            name, dot, operands = m.groups()
            if name + dot in expected:
                code = translate(name, dot, operands)
                if code:
                    result.append(code)
                    done[name + dot] += 1
            elif name + dot in missing_cr:
                # The comparison itself is implemented, only its cr6 result is not.
                result.append(lines[i + 1])
                result.append(f"\tPPC_VectorCompareCR(ctx.cr6, ctx.{operands.split(',')[0]});\n")
                lines[i + 1] = ""
        text = "".join(result)
        out = out_dir / raw.name
        if not out.exists() or out.read_text() != text:
            out.write_text(text)

    for stale in {p.name for p in out_dir.iterdir()} - {p.name for p in raw_dir.iterdir()}:
        (out_dir / stale).unlink()

    unhandled = {n: c - done[n] for n, c in expected.items() if c != done[n]}
    print(f"{sum(done.values())} unimplemented instructions filled in ({len(done)} kinds)")
    if unhandled:
        print(f"ERROR: not handled: {unhandled}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
