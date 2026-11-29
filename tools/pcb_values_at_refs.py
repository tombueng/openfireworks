"""Show every footprint's Value on its side's silkscreen -- NOT fabricated: tools/pcb/gen_outputs_v2.py plots gerbers with --exclude-value -- at exactly the Reference position (same size, angle,
justification, mirroring), visible. References stay as they are on the silkscreen. In pcbnew the two
can then be toggled: Appearance -> Objects -> "Footprint Values" / "Footprint References" ; 3D viewer: Appearance
-> "Values" / "References" (Eco/User layers are all drawn on the top side, Fab not at all). Also points F1/U9 to their own 3D models.
Run with pcbnew closed:  python3 tools/pcb_values_at_refs.py hw/openfireworks_v2.kicad_pcb"""
import sys, pcbnew

MODELS = {"F1": "${KIPRJMOD}/3dmodels/parts/Fuse_2920L150DR.step",
          "U9": "${KIPRJMOD}/3dmodels/parts/SOT-223-5_LP38692MP.step"}
path = sys.argv[1]
b = pcbnew.LoadBoard(path)
n = 0
for fp in b.GetFootprints():
    r, v = fp.Reference(), fp.Value()
    v.SetLayer(pcbnew.B_SilkS if fp.IsFlipped() else pcbnew.F_SilkS)  # the 3D viewer draws only silk per side
    v.SetPosition(r.GetPosition())
    v.SetTextAngle(r.GetTextAngle())
    v.SetTextSize(r.GetTextSize())
    v.SetTextThickness(r.GetTextThickness())
    v.SetHorizJustify(r.GetHorizJustify())
    v.SetVertJustify(r.GetVertJustify())
    v.SetMirrored(r.IsMirrored())
    v.SetKeepUpright(r.IsKeepUpright())
    v.SetVisible(True)
    n += 1
    ref = fp.GetReference()
    if ref in MODELS and len(fp.Models()):
        fp.Models()[0].m_Filename = MODELS[ref]
b.Save(path)
print(f"{n} values placed at their references; F1/U9 models set")
