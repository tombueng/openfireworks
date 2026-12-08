#!/usr/bin/env python3
"""Screw-closure check (CAD booleans on the generated solids, ~1-2 min) + the section drawing.

1. base and lid are ONE solid each (nothing floats);
2. closed lid vs base: no overlap; the lid seats on the four column rings (ring-on-column contact area at the seat
   plane) while the outer walls keep SEAT_GAP to the lid at the parting;
3. the four ISO 4762 M4 screws in place: head + shank clear of the base (counterbore, bridge layers, clearance
   hole), and in the lid they only cut the thread they form in the pilot (volume = the annulus between pilot and
   M4 over the engagement length -- anything more would be a screw running into the wrong material);
4. option heat-set insert: the lid drilled out Ø INSERT_D x INSERT_DRILL; the insert only meets the hole wall
   (knurl interference), never the ring; its melt bulge fits the pit;
5. numbers: holes, pit, ring, column walls, engagement, screw length window (ISO length tolerance included);
6. drawing renders/screw_section.png (two sections through a column, from the generated STLs).

Run: tools/cadenv/bin/python enclosure/check_screws.py   (after gen_enclosure.py)
"""
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_enclosure as E                                    # noqa: E402
from build123d import Axis, GeomType                         # noqa: E402

TOL = 0.02          # mm3 of numerical overlap allowed
bad = []


def vol(s):
    if s is None:
        return 0.0
    return sum(x.volume for x in s.solids())


def check(cond, msg):
    print(("  ok    " if cond else "  FAIL  ") + msg)
    if not cond:
        bad.append(msg)


sp = E.screw_specs()
print("[0] numbers")
print("  screw      M4 x %.0f ISO 4762 (head Ø%.1f x %.1f; ISO 7380 / DIN 7985 fit too), %d pcs, from below" % (E.SCREW_L, E.HEAD_D, E.HEAD_K,
                                                                            len(E.COLUMNS)))
print("  base       counterbore Ø%.1f x %.2f deep (socket head %.2f recessed), bridge layers 2 x %.1f mm, clearance Ø%.1f "
      "x %.1f (column between head and seat), column wall around the counterbore >= %.1f"
      % (E.CB_D, E.CB_DEPTH, sp["head_recess"], E.BRIDGE_L, E.CLR_D, sp["grip"], sp["cb_wall"]))
print("  base       solid column floor -> seat z %.1f (%.1f mm), socket Ø%.1f for the tower, skin %.1f"
      % (E.Z_SEAT, sp["base_col_h"], 2 * (E.TOWER_R + E.SOCKET_CLR), E.SKIN))
print("  lid tower  Ø%.1f, %.1f mm from the parting down to the seat; ring Ø%.1f -> Ø%.1f = %.1f mm wide, %.0f mm2"
      % (2 * E.TOWER_R, sp["tower_len"], E.PIT_D, 2 * E.TOWER_R, sp["ring_w"], sp["ring_area"]))
print("  lid tower  pit Ø%.1f x %.1f (insert OD %.1f + %.2f all round for the melt bulge); pilot Ø%.1f x %.1f "
      "(wall %.1f); drill-out Ø%.1f x %.1f (wall %.1f), drill point %.2f under the display face"
      % (E.PIT_D, E.PIT_H, E.INSERT_OD, sp["pit_margin"], E.PILOT_D, E.Z_PILOT_TOP - E.Z_PIT, sp["wall_pilot"],
         E.INSERT_D, E.INSERT_DRILL, sp["wall_insert"], sp["skin_over_drill"]))
print("  direct     thread engagement %.1f mm (%.1f with a -%.2f mm short screw), tip %.1f mm before the pilot end"
      % (sp["engage_direct"], sp["engage_direct_min"], E.SCREW_L_TOL, sp["tip_to_pilot_end"]))
print("  insert     insert z %.1f..%.1f, screw tip %.1f, engages %.1f mm of the insert even if short, %.1f before the "
      "drilled end" % (E.Z_PIT, sp["insert_top"], E.Z_TIP, sp["engage_insert_min"], sp["tip_to_drill_end"]))


def length_rows():
    """markdown table of the usable M4 lengths (also pasted into enclosure/README.md)"""
    heads = {"ISO 4762 socket head": "4762", "ISO 7380 button head": "7380", "DIN 7985 pan head": "7985"}
    md = ["| M4 x L | direct: washers | engagement | tip to pilot end | inserts: washers | in insert | tip to drilled end "
          "| heads that fit (head + washers in the counterbore) |", "|---|---|---|---|---|---|---|---|"]
    mark = lambda m: {"ok": "", "short": " short", "no": " too short"}[m["status"]]
    for r in E.length_table():
        d, i = r["direct"], r["insert"]
        both = [heads[h] for h in E.HEADS if d["heads"][h] and i["heads"][h]]
        only_d = [heads[h] for h in E.HEADS if d["heads"][h] and not i["heads"][h]]
        hs = ", ".join(both) if both else "none"
        if only_d:
            hs += (" + " if both else " -- direct only: ") + ", ".join(only_d) + (" (direct only)" if both else "")
        b = "**" if r["L"] == E.SCREW_L else ""
        md.append("| %s%d%s | %d | %.1f%s | %.1f | %d | %.1f%s | %.1f | %s |" % (
            b, r["L"], b, d["n"], d["eng"], mark(d), d["clear"], i["n"], i["eng"], mark(i), i["clear"], hs))
    return md


print("  lengths    (washers = DIN 125-A M4, %.1f mm, stacked under the head in the Ø%.1f counterbore; engagement >= %.0f "
      "ok, %.0f..%.0f short; tip clearance nominal >= %.1f / %.1f)" % (E.WASHER_T, E.CB_D, E.ENGAGE_OK,
      E.ENGAGE_MIN, E.ENGAGE_OK, E.CLEAR_MIN, E.CLEAR_MIN_INS))
for line in length_rows():
    print("    " + line)
print("  envelope   %.1f x %.1f x %.1f mm (corner blocks %.1f mm wide, %.1f mm proud of the N/S walls)"
      % (E.OX1 - E.OX0, sp["envelope_y"], E.Z_lid_out - E.Z_base_out, sp["block_w"], sp["bulge"]))
check(sp["ring_w"] >= 2.5 and sp["wall_insert"] >= 3.0 and sp["pit_margin"] >= 1.0 and E.PIT_H >= 2.0,
      "ring %.1f mm (>= 2.5), wall around the insert %.1f (>= 3), pit margin %.2f (>= 1), pit %.1f deep"
      % (sp["ring_w"], sp["wall_insert"], sp["pit_margin"], E.PIT_H))
check(sp["engage_direct_min"] >= 8.0 and sp["tip_to_pilot_end"] - E.SCREW_L_TOL >= 1.0 and
      sp["engage_insert_min"] >= E.INSERT_L - 0.7 and sp["tip_to_drill_end"] - E.SCREW_L_TOL >= 0.5,
      "M4 x %.0f (recommended, no washer): engages >= 8 mm direct and the whole insert, never bottoms out (+-%.2f "
      "length tolerance)" % (E.SCREW_L, E.SCREW_L_TOL))
ok_l = [r["L"] for r in E.length_table() if r["direct"]["status"] == "ok" and r["insert"]["status"] == "ok"
        and r["direct"]["heads"]["ISO 4762 socket head"] and r["insert"]["heads"]["ISO 4762 socket head"]]
check(set(range(14, 23, 2)) <= set(ok_l), "socket-head M4 x %s fit direct and with inserts (with washers as listed)"
      % "/".join(map(str, ok_l)))

print("\n[1] solids")
base, lid = E.build_base(), E.build_lid()
nb, nl = len(base.solids()), len(lid.solids())
print("  base %.1f cm3, lid %.1f cm3" % (base.volume / 1000, lid.volume / 1000))
check(nb == 1 and nl == 1, "base and lid are one solid each (%d / %d): nothing floats" % (nb, nl))

print("\n[2] closed case")
ov = vol(base & lid)
check(ov < TOL, "lid vs base overlap %.4f mm3" % ov)
zb = base.bounding_box().max.Z
check(abs(E.PART - zb - E.SEAT_GAP) < 1e-3, "outer walls end at z %.2f: %.2f mm under the lid at the parting"
      % (zb, E.PART - zb))


def faces_at(solid, z, up):
    out = []
    for f in solid.faces():
        if f.geom_type != GeomType.PLANE:
            continue
        bb = f.bounding_box()
        if abs(bb.min.Z - z) < 1e-4 and abs(bb.max.Z - z) < 1e-4 and (f.normal_at().Z > 0.99) == up:
            out.append(f)
    return out


lid_f = faces_at(lid, E.Z_SEAT, up=False)
base_f = faces_at(base, E.Z_SEAT, up=True)
contact = 0.0
for a in lid_f:
    for b in base_f:
        c = a & b
        contact += sum(f.area for f in c.faces()) if c is not None else 0.0
check(abs(contact - 4 * sp["ring_area"]) < 0.02 * 4 * sp["ring_area"],
      "lid seats on the 4 column rings at z %.1f: contact %.0f mm2 (4 x %.0f, the full ring)"
      % (E.Z_SEAT, contact, sp["ring_area"]))
# nothing else of the lid touches the base from above: the only lid faces facing down onto base material are the rings
low = min(f.bounding_box().min.Z for f in lid.faces())
check(abs(low - E.Z_SEAT) < 1e-3, "the tower rings are the lowest lid faces (z %.2f)" % low)

print("\n[3] screws in place (direct thread)")
screws, inserts = E.hardware()
thread = math.pi * ((E.SCREW_D / 2) ** 2 - (E.PILOT_D / 2) ** 2) * sp["engage_direct"]
for (name, s), (x, y, side) in zip(screws, E.COLUMNS):
    vb, vl = vol(s & base), vol(s & lid)
    check(vb < TOL and abs(vl - thread) < 0.03 * thread,
          "%s at x %.1f y %.1f: clear of the base (%.3f mm3); in the lid only the formed thread (%.1f of %.1f mm3)"
          % (name, x, y, vb, vl, thread))

print("\n[4] heat-set insert option (lid drilled out Ø%.1f x %.1f)" % (E.INSERT_D, E.INSERT_DRILL))
from build123d import Pos, Cylinder                       # noqa: E402
drills = None
for x, y, _s in E.COLUMNS:
    d = Pos(x, y, (E.Z_PIT + E.Z_DRILL_TOP) / 2) * Cylinder(radius=E.INSERT_D / 2, height=E.INSERT_DRILL)
    drills = d if drills is None else drills + d
lid_d = lid - drills
knurl = math.pi * ((E.INSERT_OD / 2) ** 2 - (E.INSERT_D / 2) ** 2) * E.INSERT_L
for (name, ins), (x, y, side) in zip(inserts, E.COLUMNS):
    vi = vol(ins & lid_d)
    check(abs(vi - knurl) < 0.03 * knurl, "%s: meets only the drilled hole wall (%.1f of %.1f mm3 knurl interference)"
          % (name, vi, knurl))
    # melt bulge: up to 1 mm radial around the insert at its mouth -> must stay inside the pit
    bulge = Pos(x, y, E.Z_PIT - 0.5) * Cylinder(radius=E.INSERT_OD / 2 + 1.0, height=1.0)
    vr = vol(bulge & lid_d)
    check(vr < TOL, "%s: a 1 mm melt bulge at the insert mouth stays in the pit, off the ring (%.3f mm3)" % (name, vr))
for (name, s), (x, y, side) in zip(screws, E.COLUMNS):
    vs = vol(s & lid_d)
    check(vs < TOL, "%s with the insert: no contact with the drilled lid (the thread is the insert's)" % name)

print("\nSCREW CHECK: " + ("ok" if not bad else "FAILED: " + "; ".join(bad)))


# ------------------------------------------------------------------ drawing
def draw():
    import numpy as np
    import trimesh
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.patches import Rectangle
    meshes = {k: trimesh.load(os.path.join(HERE, "of_%s.stl" % k), force="mesh") for k in ("base", "lid", "screws",
                                                                                           "inserts")}
    x, y, _ = next(c for c in E.COLUMNS if c[2] == 'N' and c[0] < 50)

    def sec(mesh, axis, c):
        """closed section loops in (u, z): axis 0 = plane x=c (u = y), axis 1 = plane y=c (u = x); the plane
        segments are chained by their (rounded) end points (no extra packages needed)"""
        n = [0, 0, 0]; n[axis] = 1
        o = [0, 0, 0]; o[axis] = c
        seg = trimesh.intersections.mesh_plane(mesh, plane_normal=n, plane_origin=o)
        if not len(seg):
            return []
        uz = seg[:, :, [1 if axis == 0 else 0, 2]]                # (u, z) in the cut plane
        key = lambda p: (round(p[0], 4), round(p[1], 4))
        nbr = {}
        for a, b in uz:
            ka, kb = key(a), key(b)
            if ka == kb:
                continue
            nbr.setdefault(ka, []).append(kb); nbr.setdefault(kb, []).append(ka)
        loops, seen = [], set()
        for start in list(nbr):
            if start in seen:
                continue
            loop, prev, cur = [start], None, start
            seen.add(start)
            while True:
                nxt = [q for q in nbr[cur] if q != prev and (q not in seen or (q == start and len(loop) > 2))]
                if not nxt:
                    break
                prev, cur = cur, nxt[0]
                if cur == start:
                    break
                loop.append(cur); seen.add(cur)
            if len(loop) > 2:
                loops.append(np.array(loop))
        return loops

    def compound(loops):
        """one Path for all loops: nesting depth by point-in-polygon, even depth CCW / odd depth CW, so holes stay
        holes with either fill rule"""
        from matplotlib.path import Path
        paths = [Path(l) for l in loops]
        verts, codes = [], []
        for i, l in enumerate(loops):
            depth = sum(1 for j, q in enumerate(paths) if j != i and q.contains_point(l[0]))
            area = 0.5 * np.sum(l[:-1, 0] * l[1:, 1] - l[1:, 0] * l[:-1, 1])
            if (area > 0) == (depth % 2 == 1):
                l = l[::-1]
            verts += list(l) + [l[0]]
            codes += [Path.MOVETO] + [Path.LINETO] * (len(l) - 1) + [Path.CLOSEPOLY]
        return Path(np.array(verts), codes)

    fig, axs = plt.subplots(1, 2, figsize=(16, 9.5))
    styles = (("base", "#9aa2ad", None), ("lid", "#5b86c9", None), ("screws", "#3a3a3a", None))
    for ax, axis, c, u0, rng, lab in ((axs[0], 0, x, y, (y - 13, y + 11), "y (mm, S → N)"),
                                      (axs[1], 1, y, x, (x - 11, x + 13), "x (mm, W → E)")):
        from matplotlib.patches import PathPatch
        for k, col, _ in styles:
            loops = sec(meshes[k], axis, c)
            if loops:
                ax.add_patch(PathPatch(compound(loops), fc=col, ec="k", lw=0.6, alpha=0.9 if k != "screws" else 0.75))
        for l in sec(meshes["inserts"], axis, c):              # option: heat-set insert (dashed)
            ax.plot(np.r_[l[:, 0], l[0, 0]], np.r_[l[:, 1], l[0, 1]], color="#c08a00", ls="--", lw=1.1)
        ax.add_patch(Rectangle((u0 - E.INSERT_D / 2, E.Z_PIT), E.INSERT_D, E.INSERT_DRILL, fill=False, ec="#c08a00",
                               ls=":", lw=1.0))
        ax.axhline(E.PART, color="r", lw=0.6, ls=":")
        ax.axhline(E.Z_SEAT, color="#1b7a35", lw=0.6, ls=":")
        ax.axhspan(E.ZF, E.ZB, color="#1b7a35", alpha=0.15)
        ax.set_aspect("equal"); ax.set_xlim(*rng); ax.set_ylim(E.Z_base_out - 1.5, E.Z_lid_out + 1.5)
        ax.set_xlabel(lab); ax.set_ylabel("z (mm)")
        t = 0.6
        for z, txt in ((E.Z_lid_out, "display face"), (E.Z_PILOT_TOP, "pilot end"), (E.Z_DRILL_TOP, "insert drill-out end"),
                       (E.Z_TIP, "screw tip (M4 x %.0f)" % E.SCREW_L), (E.PART, "parting (walls %.1f short)" % E.SEAT_GAP),
                       (E.Z_PIT, "pit floor = insert mouth"), (E.Z_SEAT, "SEAT: ring on column"),
                       (E.Z_CB, "head bearing face"), (E.Z_base_out, "base bottom")):
            ax.annotate(txt + "  z %.1f" % z, xy=(rng[1] - t, z), xytext=(rng[1] + 0.3, z), fontsize=7.5,
                        va="center", annotation_clip=False, arrowprops=dict(arrowstyle="-", lw=0.4, color="0.4"))
    axs[0].set_title("section x = %.1f through the NW column (N wall to the right)" % x, fontsize=10)
    axs[1].set_title("section y = %.1f through the NW column (W face to the left)" % y, fontsize=10)
    fig.suptitle("Screw column: ISO 4762 M4 x %.0f from below.  Base (grey): counterbore Ø%.1f x %.1f + bridge layers, "
                 "clearance Ø%.1f, solid column to the seat.\nLid (blue): tower Ø%.0f, ring %.1f mm wide around a pit "
                 "Ø%.1f x %.1f, pilot Ø%.1f (direct thread %.1f mm). Dashed/dotted amber: option M4 heat-set insert "
                 "%.1f x %.1f in a Ø%.1f x %.2f drill-out.  Green band = PCB."
                 % (E.SCREW_L, E.CB_D, E.CB_DEPTH, E.CLR_D, 2 * E.TOWER_R, sp["ring_w"], E.PIT_D, E.PIT_H, E.PILOT_D,
                    sp["engage_direct"], E.INSERT_OD, E.INSERT_L, E.INSERT_D, E.INSERT_DRILL), fontsize=10)
    fig.tight_layout(rect=(0, 0, 0.93, 0.95))
    out = os.path.join(HERE, "renders", "screw_section.png")
    fig.savefig(out, dpi=120)
    print("drawing:", out)


if "--no-image" not in sys.argv:
    draw()
sys.exit(1 if bad else 0)
