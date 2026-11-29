"""3D models for F1 (Littelfuse 2920L150DR) and U9 (TI LP38692MP-3.3, SOT-223-5); the KiCad 10 library has none.
Dimensions: hw/datasheets/respin3/Littelfuse_2920L.pdf (A 6.73-7.98, B 4.80-5.44, C 0.75-1.25 mm) and
the LP38692 datasheet (SOT-223-5 body 6.50 x 3.56 mm) + KiCad footprint SOT-223-5 pad positions.
Origin = footprint origin, z = 0 = board top."""
from build123d import Box, Pos, Compound, Color, export_step

def fuse_2920():
    L, W, H, T = 7.37, 5.10, 1.00, 0.9          # nominal; T = terminal length
    body = Pos(0, 0, H / 2) * Box(L - 2 * T, W, H * 0.92)
    body.color = Color(0.20, 0.20, 0.22); body.label = "body"
    terms = []
    for sx in (-1, 1):
        t = Pos(sx * (L - T) / 2, 0, H / 2) * Box(T, W, H)
        t.color = Color(0.80, 0.80, 0.78); t.label = "terminal"
        terms.append(t)
    return Compound(children=[body] + terms)

def sot223_5():
    BX, BY, BH, Z0 = 3.56, 6.50, 1.60, 0.10     # body across x (leads at -x, tab at +x), along y
    body = Pos(0, 0, Z0 + BH / 2) * Box(BX, BY, BH)
    body.color = Color(0.12, 0.12, 0.13); body.label = "body"
    parts = [body]
    for y in (-2.25, -0.75, 0.75, 2.25):         # pins 1-4, KiCad footprint pad centres
        lead = Pos(-(BX / 2 + 0.8), y, 0.13) * Box(1.6, 0.6, 0.26)
        lead.color = Color(0.80, 0.80, 0.78); lead.label = "lead"
        parts.append(lead)
    tab = Pos(BX / 2 + 0.8, 0, 0.13) * Box(1.6, 3.0, 0.26)
    tab.color = Color(0.80, 0.80, 0.78); tab.label = "tab"
    parts.append(tab)
    return Compound(children=parts)

if __name__ == "__main__":
    export_step(fuse_2920(), "hw/3dmodels/parts/Fuse_2920L150DR.step")
    export_step(sot223_5(), "hw/3dmodels/parts/SOT-223-5_LP38692MP.step")
    print("ok")
