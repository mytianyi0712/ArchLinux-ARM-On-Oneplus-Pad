#!/usr/bin/env python3
"""Generate opd-mt6375-zcv.h from the stock OPD2407 battery profile.

Source: dtbo_b-e01-id1-rev0.dts (fragment@36, mtk_gauge).
Each point is <used(0.1mAh) ocv(0.1mV) r(0.1mohm) ...>; only the first
three columns are needed.  The five tables are t0..t4 = 50/25/10/0/-10 C.
"""
import re
import sys

SRC = "/home/mytianyi/Projects/efi/work/reverse/02-dtbo/dts/dtbo_b-e01-id1-rev0.dts"
OUT = "/home/mytianyi/Projects/efi/work/charger/opd-mt6375-zcv.h"
TEMPS = [50, 25, 10, 0, -10]

text = open(SRC).read()

def table(n):
    m = re.search(r"battery0-profile-t%d = <([^>]*)>;" % n, text)
    if not m:
        sys.exit("t%d not found" % n)
    vals = [int(x, 16) for x in m.group(1).split()]
    pts = [vals[i:i + 7] for i in range(0, len(vals), 7)]
    pts = [p for p in pts if len(p) == 7]
    return [(int(round(p[0] / 10)), int(round(p[1] / 10)), int(round(p[2] / 10)))
            for p in pts]

out = []
out.append("/* SPDX-License-Identifier: GPL-2.0 */")
out.append("/*")
out.append(" * OPD2407 stock battery OCV/SOC profile, generated from")
out.append(" * dtbo_b-e01-id1-rev0.dts fragment@36 (mtk_gauge).")
out.append(" *")
out.append(" * point = { used_mah, ocv_mv, r_mohm }; used counts UP from full")
out.append(" * (0 = 100%% SOC) and the last point is the table's usable charge.")
out.append(" * Tables are the vendor's t0..t4 = 50/25/10/0/-10 degrees C.")
out.append(" * Regenerate with work/charger/gen-zcv.py, do not hand edit.")
out.append(" */")
out.append("#ifndef _OPD_MT6375_ZCV_H")
out.append("#define _OPD_MT6375_ZCV_H")
out.append("")
out.append("struct opd_zcv_point {")
out.append("\tu16 used_mah;")
out.append("\tu16 ocv_mv;")
out.append("\tu16 r_mohm;")
out.append("};")
out.append("")
for n, t in enumerate(TEMPS):
    pts = table(n)
    out.append("/* %d C, %d points, %.1f mAh */" % (t, len(pts), pts[-1][0]))
    out.append("static const struct opd_zcv_point opd_zcv_t%d[] = {" % n)
    for i in range(0, len(pts), 4):
        row = pts[i:i + 4]
        out.append("\t" + " ".join("{%5d,%5d,%4d}," % p for p in row))
    out.append("};")
    out.append("")
out.append("#define OPD_ZCV_TABLES \\")
out.append("\t{ .temp_c = 50,  .points = opd_zcv_t0, .num = ARRAY_SIZE(opd_zcv_t0) }, \\")
out.append("\t{ .temp_c = 25,  .points = opd_zcv_t1, .num = ARRAY_SIZE(opd_zcv_t1) }, \\")
out.append("\t{ .temp_c = 10,  .points = opd_zcv_t2, .num = ARRAY_SIZE(opd_zcv_t2) }, \\")
out.append("\t{ .temp_c = 0,   .points = opd_zcv_t3, .num = ARRAY_SIZE(opd_zcv_t3) }, \\")
out.append("\t{ .temp_c = -10, .points = opd_zcv_t4, .num = ARRAY_SIZE(opd_zcv_t4) }")
out.append("")
out.append("#endif /* _OPD_MT6375_ZCV_H */")

open(OUT, "w").write("\n".join(out) + "\n")
print("wrote", OUT)
for n, t in enumerate(TEMPS):
    pts = table(n)
    print("t%d %4d C: %3d points, qmax=%5d mAh, top=%4d mV, bottom=%4d mV" %
          (n, t, len(pts), pts[-1][0], pts[0][1], pts[-1][1]))