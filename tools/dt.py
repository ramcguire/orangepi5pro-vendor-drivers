#!/usr/bin/env python3
"""Device tree helpers for tools/overlays.sh.

    tools/dt.py overlay x.dtsi                       # a dt/ .dtsi as overlay source
    tools/dt.py normalize x.dtb                      # sorted, phandles as paths, for diffing
    tools/dt.py order base.dtb ours.dtb merged.dtb

overlay: / becomes &{/}, and `x = &label;` under / the label's path (in an overlay it would
be the fragment's). Fragments apply in file order, so blocks go &label on Armbian's labels,
then /, then &label on the .dtsi's own, which dtc merges into / only after it (otherwise
&vdec0_mmu's disabled would beat &rkvdec0_mmu's okay). Applying reverses each node's new
children, and probe order (so core numbering) follows node order, so they're written
reversed.

normalize: builds number phandles differently, so references become &/path with their
cells, and phandles and __symbols__/__fixups__/__local_fixups__ go. Unparsable properties
stay as they are, so they still diff.

order: fails unless merged (base plus one overlay) keeps ours's order of new and existing
children, which normalize's sorted output can't show.
"""
import re
import subprocess
import sys

HEADER = """/dts-v1/;
/plugin/;

#include <dt-bindings/clock/rockchip,rk3588-cru.h>
#include <dt-bindings/interrupt-controller/arm-gic.h>
#include <dt-bindings/interrupt-controller/irq.h>
#include <dt-bindings/power/rk3588-power.h>
#include <dt-bindings/reset/rockchip,rk3588-cru.h>

"""
SPECIAL = ("__symbols__", "__fixups__", "__local_fixups__")
IDENT = r"[A-Za-z_][A-Za-z0-9_]*"


def depth(line):
    return line.count("{") - line.count("}")


def dts(dtb, sort=False):
    """dtc's source for a .dtb, as lines."""
    cmd = ["dtc", "-q", "-I", "dtb", "-O", "dts"] + (["-s"] if sort else []) + [dtb]
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout.splitlines()


# dtc's output: "name {" or "label: name {", and "};".
DTC_NODE = re.compile(r"^(\s*)(?:[\w-]+: )?([\w,.@+-]+|/) \{$")
DTC_PROP = re.compile(r"^(\s*)([\w,.+#?-]+) = (.*);$")


def walk(lines):
    """Yield (path, parent path, line, prop name or None, value or None, opens a node)."""
    stack = []

    def path(s):
        return ("/" + "/".join(s[1:])) if s else ""

    for line in lines:
        if m := DTC_NODE.match(line):
            stack.append(m.group(2))
            yield path(stack), path(stack[:-1]), line, None, None, True
        elif line.strip() == "};":
            yield path(stack), path(stack[:-1]), line, None, None, False
            stack.pop()
        elif m := DTC_PROP.match(line):
            yield path(stack), path(stack[:-1]), line, m.group(2), m.group(3), False
        else:
            yield path(stack), path(stack[:-1]), line, None, None, False


def special(path):
    return path.split("/")[1:2] and path.split("/")[1] in SPECIAL


# --- overlay ---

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


# --- normalize ---

# Specifier lists: phandle, then the provider's #<cells> cells.
CELLS = {
    "clocks": "#clock-cells",
    "assigned-clocks": "#clock-cells",
    "assigned-clock-parents": "#clock-cells",
    "resets": "#reset-cells",
    "iommus": "#iommu-cells",
    "power-domains": "#power-domain-cells",
    "phys": "#phy-cells",
    "dmas": "#dma-cells",
    "thermal-sensors": "#thermal-sensor-cells",
    "cooling-device": "#cooling-cells",
    "pwms": "#pwm-cells",
    "io-channels": "#io-channel-cells",
    "sound-dai": "#sound-dai-cells",
    "mboxes": "#mbox-cells",
    "interrupts-extended": "#interrupt-cells",
    "gpio": "#gpio-cells",
    "gpios": "#gpio-cells",
}
# Lists of bare phandles.
BARE = re.compile(
    r"^(interrupt-parent|operating-points-v2|remote-endpoint|cpu|cpus|sram|memory-region"
    r"|nvmem-cells|trip|phy-handle|i2c-bus|ddc-i2c-bus|pinctrl-\d+|mmc-pwrseq"
    r"|cpu-idle-states|next-level-cache|[\w,-]+-supply"
    r"|snps,(axi|mtl-rx|mtl-tx)-config|simple-audio-card,[\w-]+-master|[\w,-]+,aux-devs"
    r"|rockchip,(srv|ccu|sram|pmu|[\w-]*grf))$"
)


class Unresolved(Exception):
    pass


def normalize(dtb):
    lines = dts(dtb, sort=True)
    path_of, props = {}, {}
    for path, _, _, name, value, _ in walk(lines):
        if name is not None:
            props.setdefault(path, {})[name] = value
            if name == "phandle":
                path_of[int(value.strip("<>"), 16)] = path

    def cell(path, key, default=0):
        v = props.get(path, {}).get(key)
        return int(v.strip("<>"), 16) if v else default

    def ph(tok):
        p = path_of.get(int(tok, 16))
        if p is None:
            raise Unresolved
        return p

    # Each layout reads one entry from tokens[i:], returns (rendered, next i).
    def specifier(key):
        def f(t, i, node, parent):
            p = ph(t[i])
            n = cell(p, key) if key else 0
            return ["&" + p] + t[i + 1 : i + 1 + n], i + 1 + n
        return f

    def fixed(before, after):
        def f(t, i, node, parent):
            p = ph(t[i + before])
            return t[i : i + before] + ["&" + p] + t[i + before + 1 : i + before + 1 + after], i + before + 1 + after
        return f

    def idmap(key):
        # iommu-map/msi-map: rid-base, phandle, base (#cells), length.
        def f(t, i, node, parent):
            p = ph(t[i + 1])
            n = cell(p, key, 1)
            return [t[i], "&" + p] + t[i + 2 : i + 3 + n], i + 3 + n
        return f

    def interrupt_map(t, i, node, parent):
        # child unit address, child specifier, parent, parent unit address, its specifier.
        a = cell(node, "#address-cells", cell(parent, "#address-cells", 2))
        c = cell(node, "#interrupt-cells")
        p = ph(t[i + a + c])
        pa, pc = cell(p, "#address-cells"), cell(p, "#interrupt-cells")
        j = i + a + c + 1
        return t[i : i + a + c] + ["&" + p] + t[j : j + pa + pc], j + pa + pc

    def layout(name):
        if name in CELLS:
            return specifier(CELLS[name])
        if name.endswith("-gpios"):
            return specifier("#gpio-cells")
        if BARE.match(name):
            return specifier(None)
        return {
            "rockchip,pins": fixed(3, 0),
            "gpio-ranges": fixed(0, 3),
            "iommu-map": idmap("#iommu-cells"),
            "msi-map": idmap("#msi-cells"),
            "interrupt-map": interrupt_map,
        }.get(name)

    def resolve(name, value, node, parent):
        f = layout(name)
        groups = re.findall(r"<([^>]*)>", value)
        if f is None or not groups or re.sub(r"<[^>]*>|,|\s", "", value):
            return value
        out = []
        try:
            for g in groups:
                t, i, res = g.split(), 0, []
                while i < len(t):
                    r, i = f(t, i, node, parent)
                    res += r
                if i != len(t):
                    raise Unresolved
                out.append("<" + " ".join(res) + ">")
        except (Unresolved, IndexError):
            return value
        return ", ".join(out)

    skip = 0
    for path, parent, line, name, value, _ in walk(lines):
        if skip or (line.endswith("{") and special(path)):
            skip += line.endswith("{") - (line.strip() == "};")
            continue
        if name == "phandle":
            continue
        if name is not None:
            indent = line[: len(line) - len(line.lstrip())]
            line = f"{indent}{name} = {resolve(name, value, path, parent)};"
        print(line)


# --- order ---


def children(dtb):
    """{parent path: [child paths in tree order]}."""
    kids = {}
    for path, parent, _, _, _, opens in walk(dts(dtb)):
        if opens and parent:
            kids.setdefault(parent, []).append(path)
    return kids


def order(base, ours, merged):
    base, ours, merged = children(base), children(ours), children(merged)
    bad = 0
    for parent, got in merged.items():
        if special(parent):
            continue
        old = set(base.get(parent, []))
        here = set(got)
        want = [p for p in ours.get(parent, []) if p in here]
        for kind, keep in (("new", lambda p: p not in old), ("existing", lambda p: p in old)):
            w = [p for p in want if keep(p)]
            g = [p for p in got if keep(p)]
            if w != g:
                bad = 1
                print(f"dt.py: {kind} children of {parent} in a different order:", file=sys.stderr)
                print(f"  ours:   {' '.join(p.rsplit('/', 1)[1] for p in w)}", file=sys.stderr)
                print(f"  merged: {' '.join(p.rsplit('/', 1)[1] for p in g)}", file=sys.stderr)
    return bad


if __name__ == "__main__":
    cmd, args = sys.argv[1:2], sys.argv[2:]
    if cmd == ["overlay"] and len(args) == 1:
        overlay(*args)
    elif cmd == ["normalize"] and len(args) == 1:
        normalize(*args)
    elif cmd == ["order"] and len(args) == 3:
        sys.exit(order(*args))
    else:
        sys.exit(__doc__)
