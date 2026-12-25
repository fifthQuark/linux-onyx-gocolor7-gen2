#!/usr/bin/env python3
"""Make Onyx's stock dtbo overlays apply harmlessly to our mainline DTB.

Onyx ABL never finds an "exact" DTB match (that needs PMIC ids etc.), so it always picks an
entry from dtbo_b and applies it to the boot DTB. If that apply fails ("Dtb overlay failed"),
the boot is refused and `fastboot continue` reports "Load Error". The overlays reference
~119 downstream labels (tlmm, soc, mdss_mdp, bolero, L11A, ...) through __fixups__, so the
base DTB needs a /__symbols__ entry for every one of them.

This tool adds /onyx-overlay-sink with one empty, disabled child per label (each with its own
phandle) and a /__symbols__ table that maps every label to its sink node. The Onyx fragments
then land inside the sink and never touch the real mainline nodes. The sink has no
"compatible", so of_platform_populate never descends into it.

usage: add_overlay_sink.py in.dtb dtbo.img out.dtb
"""
import struct
import sys

import fdt


def overlay_labels(dtbo_path):
    d = open(dtbo_path, "rb").read()
    magic, _total, _hsz, esz, cnt, eoff = struct.unpack_from(">6I", d, 0)
    assert magic == 0xD7B7AB1E, "not a dtbo image"
    labels = set()
    for k in range(cnt):
        sz, off = struct.unpack_from(">2I", d, eoff + k * esz)
        ov = fdt.parse_dtb(d[off:off + sz])
        for p in ov.get_node("/__fixups__").props:
            labels.add(p.name)
    return sorted(labels)


def max_phandle(node, cur=0):
    p = node.get_property("phandle")
    if p is not None:
        cur = max(cur, p.value)
    for n in node.nodes:
        cur = max_phandle(n, cur)
    return cur


def main():
    src, dtbo, out = sys.argv[1:4]
    t = fdt.parse_dtb(open(src, "rb").read())
    if t.exist_node("/__symbols__"):
        sys.exit("input already has __symbols__; refusing to mix real and sink labels")
    labels = overlay_labels(dtbo)
    ph = max_phandle(t.root) + 1
    sink = fdt.Node("onyx-overlay-sink")
    syms = fdt.Node("__symbols__")
    for lab in labels:
        n = fdt.Node(lab)
        n.append(fdt.PropStrings("status", "disabled"))
        n.append(fdt.PropWords("phandle", ph))
        ph += 1
        sink.append(n)
        syms.append(fdt.PropStrings(lab, "/onyx-overlay-sink/" + lab))
    t.root.append(sink)
    t.root.append(syms)
    blob = t.to_dtb(version=17)
    open(out, "wb").write(blob)
    print(f"{len(labels)} sink labels, phandles up to {ph - 1}, {len(blob)} bytes -> {out}")


if __name__ == "__main__":
    main()
