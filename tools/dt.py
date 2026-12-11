#!/usr/bin/env python3
"""A dt/ .dtsi as overlay source, for tools/overlays.sh.

    tools/dt.py overlay x.dtsi

/ becomes &{/}, and `x = &label;` under / the label's path (in an overlay it would be the
fragment's). Fragments apply in file order, so blocks go &label on Armbian's labels, then /,
then &label on the .dtsi's own, which dtc merges into / only after it (otherwise
&vdec0_mmu's disabled would beat &rkvdec0_mmu's okay). Applying reverses each node's new
children, and probe order (so core numbering) follows node order, so they're written
reversed.
"""
import re
import sys

HEADER = """/dts-v1/;
/plugin/;

#include <dt-bindings/clock/rockchip,rk3588-cru.h>
#include <dt-bindings/interrupt-controller/arm-gic.h>
#include <dt-bindings/interrupt-controller/irq.h>
#include <dt-bindings/power/rk3588-power.h>
#include <dt-bindings/reset/rockchip,rk3588-cru.h>

"""
IDENT = r"[A-Za-z_][A-Za-z0-9_]*"


def depth(line):
    return line.count("{") - line.count("}")


# A node header in source: "name {" or "label: name {", maybe a whole node on one line.
SRC_NODE = re.compile(r"^(?:[\w-]+:\s*)?[\w,.@+#-]+\s*\{")


def block_end(lines, i):
    """Index of the "};" closing the node whose header is lines[i]."""
    d = 0
    for j in range(i, len(lines)):
        d += depth(lines[j])
        if d == 0:
            return j
    sys.exit(f"dt.py: no end for the node at line {i + 1}: {lines[i]!r}")


def reorder(lines):
    """One node's body, with its child nodes reversed, recursively."""
    props, nodes, pending = [], [], []
    i = 0
    while i < len(lines):
        s = lines[i].strip()
        if not s or s.startswith("//"):
            pending.append(lines[i])
            i += 1
        elif s.startswith("/*"):
            j = i
            while "*/" not in lines[j]:
                j += 1
            pending += lines[i : j + 1]
            i = j + 1
        elif SRC_NODE.match(s):
            j = block_end(lines, i)
            if j == i:
                nodes.append(pending + [lines[i]])
            else:
                nodes.append(pending + [lines[i]] + reorder(lines[i + 1 : j]) + [lines[j]])
            pending = []
            i = j + 1
        else:
            j = i
            while not lines[j].strip().endswith(";"):
                j += 1
            props.append(pending + lines[i : j + 1])
            pending = []
            i = j + 1
    nodes.reverse()
    return [l for p in props for l in p] + [l for n in nodes for l in n] + pending


def reverse(lines):
    """Every top-level block with its children reversed."""
    out, i = [], 0
    while i < len(lines):
        if lines[i].rstrip().endswith("{"):
            j = block_end(lines, i)
            out += [lines[i]] + reorder(lines[i + 1 : j]) + [lines[j]]
            i = j + 1
        else:
            out.append(lines[i])
            i += 1
    return out


def overlay(dtsi):
    with open(dtsi, encoding="utf-8") as f:
        lines = f.read().split("\n")
    if lines and lines[-1] == "":
        lines.pop()

    # The file's labels, and the paths of the nodes under /.
    own, path = set(), {}
    inroot, rdepth = False, 0
    for line in lines:
        if m := re.match(rf"^[ \t]*({IDENT}):", line):
            own.add(m.group(1))
            if inroot and rdepth == 1:
                node = re.sub(r"[ \t]*\{.*", "", line[m.end() :].lstrip())
                path[m.group(1)] = "/" + node
        if not inroot and line.startswith("/ {"):
            inroot = True
        if inroot:
            rdepth += depth(line)
            if rdepth == 0:
                inroot = False

    # Each top-level block, with the lines before it, into early, root or late.
    text = {"early": "", "root": "", "late": ""}
    block, pending, d = None, "", 0
    for line in lines:
        if block == "root" and (m := re.search(rf"= &({IDENT});", line)):
            if m.group(1) not in path:
                sys.exit(f"dt.py: {dtsi}: no node under / for the path reference &{m.group(1)}")
            line = f'{line[: m.start()]}= "{path[m.group(1)]}";{line[m.end() :]}'
        if not block and line.startswith("/ {"):
            block = "root"
            line = "&{/} {" + line[3:]
        if not block and (m := re.match(rf"^&({IDENT})", line)):
            block = "late" if m.group(1) in own else "early"
        if block:
            text[block] += pending + line + "\n"
            pending = ""
            d += depth(line)
            if d == 0:
                block = None
            continue
        pending += line + "\n"

    src = HEADER + pending + text["early"] + "\n" + text["root"] + "\n" + text["late"]
    sys.stdout.write("\n".join(reverse(src.split("\n"))))


if __name__ == "__main__":
    if sys.argv[1:2] == ["overlay"] and len(sys.argv) == 3:
        overlay(sys.argv[2])
    else:
        sys.exit(__doc__)
