#!/usr/bin/env python3
"""Solid check of the press-flap latches (CAD booleans, ~2 min):

1. base and lid are ONE solid each (every flap hangs from its hinge, every tooth / lug is attached);
2. closed lid vs base: no overlap (the lugs touch the teeth on the catch line, nothing more);
3. every flap turned in to its stop (about its hinge line) vs the rest of the base: it only meets the 45 deg
   stop floor (and its own hinge root, which is left out of the test);
4. every flap at the rest position vs the closed lid: clear of the tongue.

Run: tools/cadenv/bin/python enclosure/check_latch.py
"""
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_enclosure as E                                    # noqa: E402
from build123d import Axis, Pos                              # noqa: E402

TOL = 0.02          # mm3 of numerical overlap allowed
bad = []


def vol(s):
    return sum(x.volume for x in s.solids()) if s is not None else 0.0


base, lid = E.build_base(), E.build_lid()
nb, nl = len(base.solids()), len(lid.solids())
print("base: %d solid(s), %.1f cm3 ; lid: %d solid(s), %.1f cm3" % (nb, base.volume / 1000, nl, lid.volume / 1000))
if nb != 1 or nl != 1:
    bad.append("base/lid not a single solid (%d/%d)" % (nb, nl))

ov = vol(base & lid)
print("closed lid & base overlap: %.4f mm3" % ov)
if ov > TOL:
    bad.append("lid overlaps base by %.3f mm3" % ov)

uh = (E.U_FI + E.U_FO) / 2
for side, xs in (('N', E.SNAP_N), ('S', E.SNAP_S)):
    for cx in xs:
        f = E._flap(cx, side)
        rest = base - f
        y_h = E.IY1 + uh if side == 'N' else E.IY0 - uh
        ang = math.degrees(E.THETA_MAX) * (-1 if side == "N" else 1)    # bottom swings inward (-y on N)
        fr = Pos(0, y_h, E.Z_HINGE) * f.moved(Pos(0, -y_h, -E.Z_HINGE)).rotate(Axis.X, ang)
        cut = E.ubox(cx - 9, cx + 9, -6, 9, E.Z_base_out - 1, E.Z_HINGE - 0.6, side)   # leave the hinge root out
        hit = vol((fr & cut) & rest)
        lid_hit = vol(f & lid)
        print("  %s latch x=%.1f: flap at its stop (%.1f deg) meets the base over %.3f mm3, flap at rest vs lid %.4f mm3"
              % (side, cx, abs(ang), hit, lid_hit))
        if hit > 2.0:
            bad.append("%s flap at x=%.1f runs into the base (%.2f mm3)" % (side, cx, hit))
        if lid_hit > TOL:
            bad.append("%s flap at x=%.1f touches the lid" % (side, cx))

print("LATCH CHECK: " + ("ok" if not bad else "FAILED: " + "; ".join(bad)))
sys.exit(1 if bad else 0)
