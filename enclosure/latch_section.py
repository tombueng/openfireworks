#!/usr/bin/env python3
"""Drawing of the press-flap latch: section through a latch centre (closed + flap at its stop, 2D kinematics) and
the outside view of the N wall at the latch. Writes renders/latch_section.png.
Run: tools/cadenv/bin/python enclosure/latch_section.py"""
import os, sys, math
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_enclosure as E
import trimesh, numpy as np
import matplotlib; matplotlib.use("Agg")
import matplotlib.pyplot as plt

base = trimesh.load(os.path.join(HERE, "of_base.stl"), force="mesh")
lid = trimesh.load(os.path.join(HERE, "of_lid.stl"), force="mesh")
cx = E.SNAP_N[0]
fig, ax = plt.subplots(1, 3, figsize=(17, 7.5), gridspec_kw=dict(width_ratios=[1.1, 1.1, 1.0]))


def section(a, mesh, x, color, alpha=0.85, du=0.0, dz=0.0):
    """outline of the mesh cut at x (plain segments: no loop assembly needed)"""
    from matplotlib.collections import LineCollection
    seg = trimesh.intersections.mesh_plane(mesh, plane_normal=[1, 0, 0], plane_origin=[x, 0, 0])
    if len(seg) == 0:
        return
    uz = np.stack([seg[:, :, 1] - E.IY1 + du, seg[:, :, 2] + dz], axis=-1)
    a.add_collection(LineCollection(uz, colors=color, linewidths=1.4))


for a, title in ((ax[0], "geschlossen (Schnitt Mitte Rastung)"), (ax[1], "Klappe am Anschlag (2D-Kinematik)")):
    section(a, base, cx, "#555b66")
    section(a, lid, cx, "#2a5caa")
    a.set_aspect("equal"); a.set_xlim(-4, 6.5); a.set_ylim(E.Z_base_out - 0.5, E.Z_lid_out + 0.5)
    a.set_title(title); a.set_xlabel("u = nach außen (mm)"); a.set_ylabel("z (mm)")
    a.axhline(E.PART, color="r", lw=0.6, ls="--")
# overlay: flap at the stop + tongue end at the matching release state
kin = E.flap_kinematics()
s_last, t_last = kin["steps"][-1][0], kin["steps"][-1][1]
W = E._rot_flap(E.wedge_poly(), E.THETA_MAX)
plate = E._rot_flap([(E.U_FI, E.Z_FB), (E.U_FO, E.Z_FB), (E.U_FO, E.Z_HINGE), (E.U_FI, E.Z_HINGE)], E.THETA_MAX)
T, dl, h = E._tongue_end(t_last)
for poly, col in ((W, "#e07b39"), (plate, "#e07b39"), (T, "#2a5caa")):
    p = np.array(poly + [poly[0]])
    ax[1].fill(p[:, 0], p[:, 1], color=col, alpha=0.55, ec="k", lw=0.8)
ax[1].text(-3.8, E.Z_base_out + 1, "Keil %.2f mm eingefahren\nHaken %.2f mm innen, Deckel %.2f mm gehoben"
           % (s_last, dl, h), fontsize=9)
# outside view of the N wall: faces looking north, flush ones light, recessed ones darker (the gaps stay white)
b = base
c, n = b.triangles_center, b.face_normals
tv = b.triangles
near = (np.abs(tv[:, :, 0] - cx) < 14).any(axis=1) & (n[:, 1] > 0.9)
for sel, col in ((near & (c[:, 1] > E.OY1 - 2.0) & (c[:, 1] <= E.OY1 - 0.05), "#7d8591"), (near & (c[:, 1] > E.OY1 - 0.05), "#c9ced6")):
    for t in tv[sel]:
        ax[2].fill(t[:, 0] - cx, t[:, 2], color=col, ec=col, lw=0.3)
ax[2].set_aspect("equal"); ax[2].set_xlim(-12, 12); ax[2].set_ylim(E.Z_base_out - 0.5, E.PART + 0.5)
ax[2].set_title("Außenansicht Nordwand (Boden): Druckfeld %.1f x %.1f mm" % (2 * E.PAD_XH, E.PAD_TOP - E.PAD_BOT - (E.WALL - E.U_FO)))
ax[2].set_xlabel("x ab Mitte Rastung (mm)")
fig.tight_layout()
out = os.path.join(HERE, "renders", "latch_section.png")
fig.savefig(out, dpi=130)
print(out)
