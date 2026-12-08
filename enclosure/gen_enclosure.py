#!/usr/bin/env python3
"""OpenFireworks enclosure (v3 clamshell) — generated from the REAL board geometry.

Orientation: the 24 channel LEDs + 2 status heads are on the board BOTTOM (B.Cu); they emit
toward that face, so the B.Cu side is the DISPLAY/FRONT face and points UP (+Z). The battery
holder + modules + USB + switch are on the board TOP (F.Cu) -> they point DOWN into the deep BASE.
Z=0 is the board B (display) surface; board F surface at z=-1.6.

Enclosure frame = the board TURNED OVER about its N-S axis (looking down on B.Cu): x 0..100 W->E,
y 0..100 S->N. From the KiCad top view that is x -> 100 - x, y -> y (a rotation, never a mirror).

Inputs (all generated, see enclosure/README.md for the pipeline):
  board_geom.json  footprints (LED list/order, jacks, modules)       <- extract_board_geom.py (pcbnew)
  board_3d.json    every part's REAL 3D bbox, enclosure frame        <- board_model.py (KiCad GLB)
Every opening and clearance is sized from board_3d.json (the 3D models), not from courtyards:
courtyards under-state connector overhang (the C3 USB-C shell sticks 2.7 mm past the board edge).

Design (clamshell, parting plane at the jack barrel axis, closed by 4 M4 screws from below):
  BASE  deep tray: the holder hangs into it, the board rests F-down on a perimeter ledge (45 deg corbel below, notched
        wherever a part hangs over it); LOWER half of each jack hole in the W/E walls; the C3 USB-C
        and the slide switch in the N wall as NOTCHES open up to the parting (the USB-C shell and the
        switch actuator stick past the board edge into the wall, so the board must drop in from
        above); the outer half of the N/S shiplap; 4 screw columns in corner blocks (below).
  LID   UPPER half of each jack hole; filler TABS that close the two N-wall notches down to just
        above the USB-C / actuator; 26 light-tube chimneys down to 0.2 mm over the board, capped by 2 mm window
        pockets; N/S board-clamp ribs; the inner shiplap lip; 4 screw receptacle towers; rounded top rim + corners.
  Outer edges rounded: vertical corners R4 (R1 where a corner block meets the wall), lid top rim R3, base bottom
  edge R1. The two edges that meet at the parting line stay SHARP (owner, 2026-11-15): closed, the case reads as one
  block.
  SCREWS FROM BELOW (owner, 2026-11-29; replaced the snap tongues + press flaps): 4 x M4 screws, recommended
  M4 x 16 ISO 4762 (ISO 7380 / DIN 7985 heads fit too). The board fills the cavity and has no mounting holes, so the
  columns stand in four CORNER BLOCKS that thicken the N and S walls at both ends (between them the N wall keeps 5 mm
  for the ports). Base: a deep counterbore Ø9.6 x 9.65 from the bottom face (the head sits high, so short screws
  reach; longer ones stack DIN 125 washers under the head), sacrificial bridge layers into the Ø4.6 clearance hole
  (no support), 3.5 mm of solid column between head and seat plane z -9.0 (below the board ledge), and above it a
  socket for the lid tower. Lid: a Ø14 tower hangs from the solid lid corner down to the seat; its end face is a
  2.8 mm wide bearing RING around a Ø8.4 x 2.5 PIT; from the pit floor a blind Ø3.5 PILOT, as deep as the lid allows,
  for thread-forming the M4 directly (M4 x 16: 10 mm), which can be drilled out Ø5.6 x 11.25 for an M4 heat-set
  insert (ruthex M4x8.1, Tappex Multisert 001M4) pressed flush with the pit floor -- the melt bulge goes into the
  pit, never onto the ring. M4 x 14..22 fit both ways (length_table()). The outer walls stop SEAT_GAP (0.1 mm)
  short of the lid at the parting, so the clamping force goes ring-on-column straight to the floor.
  Numbers: screw_specs(); checks: check_screws.py (CAD booleans + screw_section.png), check_fit.py.
  Outside the N wall: a shallow plug-overmold recess around the C3 USB-C (so a standard plug seats
  fully; USB-C programs the C3 -- respin 3 has no charger), and a finger recess around
  the 5MS1 slide-switch knob, which sticks out of the board edge through the wall.
  W/E walls end flush with the jack barrels. The lid lip has 0.2 mm clearance in the base recess and
  the board is clamped by short crush bumps on the lid ribs.

Run: tools/cadenv/bin/python enclosure/gen_enclosure.py
Outputs: enclosure/of_base.step/.stl, of_lid.step/.stl, of_assembly.step, of_screws.step/.stl (bought, in place),
         of_inserts.stl (optional inserts, check only), of_sma_pigtail.step/.stl, of_antenna.step
"""
import os, json, math
from build123d import (Box, Pos, Rot, Compound, Color, export_step, export_stl, fillet, Axis, Cylinder, loft, Rectangle,
                       Plane)

HERE = os.path.dirname(os.path.abspath(__file__))
G_BOARD = json.load(open(os.path.join(HERE, "board_geom.json")))   # board frame, seen from the TOP (F.Cu)
_B3 = os.path.join(HERE, "board_3d.json")
if not os.path.exists(_B3):
    raise SystemExit("board_3d.json missing: run  tools/cadenv/bin/python enclosure/board_model.py  first")
B3 = json.load(open(_B3))                                            # real 3D bboxes, ENCLOSURE frame

# ---- board ----
BX0, BX1 = 0.0, 100.0
BY0, BY1 = 0.0, 100.0
TH = 1.6
ZB = 0.0                       # board B (display) surface (up)
ZF = -TH                       # board F surface (down)
KICAD_OX, KICAD_OY = 98.5, 155.0          # board corner in KiCad mm: board_x = kx - 98.5, board_y = 155 - ky


def flip_x(x):
    """Board x (top view) -> enclosure x: the board is turned over about its N-S axis."""
    return BX0 + BX1 - x


def board_to_enclosure(g):
    """board_geom.json (top view) -> the enclosure frame (display side up, looking down on B.Cu).

    Turning the board over is a ROTATION about its N-S axis: x -> 100 - x, y -> y. Using the top-view
    x unchanged with B.Cu up would build the case for the MIRROR IMAGE of the board (the bug before
    2026-11-14: the C3 USB-C and switch holes sat on the wrong side of the N wall)."""
    def fx(d):
        d = dict(d); d["x"] = flip_x(d["x"])
        if "xmin" in d: d["xmin"], d["xmax"] = flip_x(d["xmax"]), flip_x(d["xmin"])
        d.pop("rot", None)          # a top-view angle; meaningless after the turn-over
        return d
    return dict(outline=g["outline"], leds=[fx(d) for d in g["leds"]], jacks=[fx(j) for j in g["jacks"]],
                mods={k: fx(v) for k, v in g["mods"].items()}, parts=[fx(p) for p in g.get("parts", [])])


G = board_to_enclosure(G_BOARD)     # everything below works in the enclosure frame


def bb3(ref, key=None):
    """((x0,y0,z0),(x1,y1,z1)) of a part from board_3d.json; key = sub-mesh name or 'N'/'S'/'E'/'W'
    for the part of it that sticks out past that board edge."""
    d = B3[ref]
    if key is None: return d["bbox"]
    if key in "NSEW": return d["beyond_edge"][key]
    return d["meshes"][key]


PARTS = {k: v for k, v in B3.items() if k != "PCB"}

# ---- measured from the real 3D models ----
JACKS = []
for _j in G["jacks"]:
    _side = "W" if _j["x"] < 50 else "E"
    (_x0, _y0, _z0), (_x1, _y1, _z1) = bb3(_j["ref"], _side)          # the barrel, outside the board edge
    JACKS.append(dict(ref=_j["ref"], side=_side, y=round((_y0 + _y1) / 2, 3),
                      zc=(_z0 + _z1) / 2, r=(_z1 - _z0) / 2))
JACK_AX_Z = round(sum(j["zc"] for j in JACKS) / len(JACKS), 2)      # barrel axis above the display face
FIT_CLR = 0.10                 # owner (2026-11-15): parts that pass through the walls get only 0.1 mm play
BARREL_R = max(j["r"] for j in JACKS)                               # PJ-320A: Ø5.0 nose
JACK_R = BARREL_R + FIT_CLR                                         # Ø5.2 half-holes
JACK_IN_W = max(bb3(j["ref"])[1][0] for j in JACKS if j["side"] == "W")   # inner end of the jack bodies
JACK_IN_E = min(bb3(j["ref"])[0][0] for j in JACKS if j["side"] == "E")
B_TOP = max(p["bbox"][1][2] for p in PARTS.values())                # tallest display-side part (jack bodies)
F_BOT = min(p["bbox"][0][2] for p in PARTS.values())                # deepest underside part (the holder)
USB_C3 = B3["A1"]["usb"]        # C3 SuperMini USB-C (program/data): shell sticks 2.7 mm into the N wall
USB = USB_C3["mouth"]           # front 1 mm of the shell (its bbox also holds the mounting legs)
ACT = bb3("SW1", "actuator")                                        # slide-switch actuator
JACK_END_W = min(bb3(j["ref"], "W")[0][0] for j in JACKS if j["side"] == "W")   # outer barrel ends
JACK_END_E = max(bb3(j["ref"], "E")[1][0] for j in JACKS if j["side"] == "E")

# ---- clamshell / parting ----
PART = JACK_AX_Z               # PARTING PLANE goes through the jack barrels

# ---- walls / envelope ----
WALL = 5.0                     # N/S walls between the corner blocks (W/E are flush with the jack barrels): the USB-C
                               # plug recess, the switch finger recess and the SMA thread length are sized for it
WLAP = 1.5                     # shiplap: base keeps outer (WALL-WLAP), lid lip is the inner WLAP
GAP = 0.4
LEDGE = 1.6
BASE_FLOOR_CLR = 2.0
BASEFLOOR = 2.5
TOPPLATE = 2.0
CEIL_CLR = 0.6                 # lid ceiling above the tallest display-side part
RCORNER = 4.0
RTOP = 3.0
RBOTTOM = 1.0                  # base bottom edge, all round

IX0, IX1 = BX0 - GAP, BX1 + GAP
IY0, IY1 = BY0 - GAP, BY1 + GAP
# W/E walls end FLUSH with the jack barrels, so a plug wider than the hole still seats on the barrel
OX0, OX1 = JACK_END_W, JACK_END_E
WALL_WE = IX0 - OX0
assert WALL_WE >= 1.5 and abs((OX1 - IX1) - WALL_WE) < 0.05, "W/E wall %.2f mm" % WALL_WE   # = nose 2.0 - GAP
OY0, OY1 = IY0 - WALL, IY1 + WALL

Z_base_in = F_BOT - BASE_FLOOR_CLR
Z_base_out = Z_base_in - BASEFLOOR
Z_lid_in = B_TOP + CEIL_CLR
Z_lid_out = Z_lid_in + TOPPLATE

# ---- N-wall ports ----
PORT_CLR = FIT_CLR             # opening around the USB-C mouth / switch knob (0.1 mm, owner's spec)
TAB_CLR = 0.15                 # lid filler tab vs the base notch, each side
SW_TRAVEL = 1.08               # 5MS1 datasheet: 2.16 mm total travel; the model shows the knob centred
SW_SLOT_XCLR = 0.6             # extra slot width left/right of the lever's travel (owner: never rub the lever)
PLUG_W, PLUG_H = 12.35, 6.5    # USB-C plug overmold envelope (USB-C spec, recommended max)
PLUG_CLR = FIT_CLR             # around the USB-C plug overmold envelope
USB_RECESS_LEFT = 0.1          # USB-C mouth to the floor of the plug recess
SW_FINGER_W, SW_FINGER_H = 14.0, 9.0
SW_PROUD = 2.0                 # the knob stands this far proud of the finger-recess floor

# ---- 2.4 GHz antenna: U.FL -> SMA(F) bulkhead pigtail, screwed into the N wall ----
# The C3 SuperMini kit (Amazon B0H128VPF2, Stemedu) ships a hinged SMA-male rod antenna and a
# U.FL -> SMA-female bulkhead pigtail (nut + toothed washer). No seller drawing exists; dimensions are
# from the Taoglas CAB.011 drawing, the same construction (hw/datasheets/antenna/Taoglas_CAB.011.pdf
# p.7): thread 1/4"-36 UNS (Ø6.35) 11.4 long with one D-flat (5.8 across), rear hex 8 AF x 3.4,
# nut 8 AF x 1.8, toothed washer Ø10.2 x 0.45, crimp sleeve Ø3.8 ~17 incl. heat-shrink, 1.13 mm
# cable (bend radius >= 4.5). CONFIRM with calipers on the owner's pigtail before printing.
# Mounting: inserted from inside (before the board), rear hex in a hex pocket of an inner pillar
# (the "thickening": anti-rotation, so screwing the antenna on never twists the U.FL cable), washer +
# nut outside on the flat wall; the hinged antenna then folds up vertical.
SMA_THREAD_D, SMA_THREAD_L, SMA_FLAT = 6.35, 11.4, 5.8
SMA_HEX_AF, SMA_HEX_L = 8.0, 3.4
SMA_NUT_AF, SMA_NUT_T = 8.0, 1.8
SMA_WASHER_D, SMA_WASHER_T = 10.2, 0.45
SMA_SLEEVE_D, SMA_SLEEVE_L = 3.8, 17.0
SMA_BEND_R = 4.5
SMA_MATE_MIN = 4.5             # free thread the antenna's SMA-male coupling nut needs past the panel nut
SMA_HOLE_D = SMA_THREAD_D + 0.3
SMA_USE_DFLAT = False          # True once the flat is confirmed on the real part -> D-shaped hole
SMA_HEX_CLR = 0.3              # hex pocket across-flats clearance
SMA_BOSS_W, SMA_BOSS_T = 12.0, 2.0   # inner pillar (from the floor) that carries the hex pocket
SMA_WALL = 4.0                 # wall the thread passes: the 4.8 mm N wall gets an outer spot face down to this,
SMA_SPOT_D = SMA_WASHER_D + 1.0  # so the antenna's coupling nut keeps >= SMA_MATE_MIN of thread
SMA_SEAT_Y = IY1 + SMA_WALL    # washer seat (outer face of the spot face)
ANT_Z = -14.0                  # axis height: below the C3 module (z >= -6.8) and the board ledge

# ---- light tubes ----
TUBE_GAP = 0.2                 # light tubes reach down to 0.2 mm over the display face (0.15 over the silk):
                               # light-tight, and a +0.16 mm thick board still lets the lid seat
TUBE_Z0 = ZB + TUBE_GAP
TUBE_WIN_Z = 1.0               # parts taller than this (minus 0.1) limit the LED window columns
TW = 0.9
WIN_DEPTH = 2.0
WIN_FIT = 0.3
WIN_HY = 3.2                   # channel window half-height (y): 6.4 mm at the 8.0 mm LED pitch leaves a 1.0 mm web
                               # between neighbouring 2 mm pockets (was 6.8 -> 0.6 mm, a single fragile print line)
WIN_PLUG_CLR = 0.15            # printed window plug: pocket minus this per side (slip fit + clear glue; 0.15 tolerates a seam bump)
WIN_SPIGOT = 0.8               # plug spigot into the light tube (locates it; tube opening minus WIN_SPIGOT_CLR per side)
WIN_SPIGOT_CLR = 0.15

# ---- shiplap lip at the parting (alignment + seal; N and S walls) ----
LAP_LO = 0.6                   # lip bottom z (just above the board)
LAP_CLR = 0.2                  # lip vs the base recess: outer face, ends and bottom (FDM fit)
LAP_X0 = 5.0                   # the lip runs x 5..95 (it merges into the screw towers at its ends)
LAP_X1 = BX0 + BX1 - LAP_X0

# ---- closure: 4 x M4 socket-head screws from BELOW (owner, 2026-11-29: "screws from below and done") ----
# The board fills the cavity (GAP 0.4) and has no mounting holes, so the four screw columns stand outside the board
# outline, in CORNER BLOCKS that thicken the N and S walls at both ends (between them the N wall keeps its 5 mm for
# the USB-C, switch and antenna ports). Per column, from below:
#   BASE  counterbore for the head (from the bottom face, sacrificial-bridge step into the clearance hole), the
#         clearance hole through a solid column that runs from the floor up to the SEAT plane, and above the seat a
#         SOCKET (radial clearance SOCKET_CLR, skin SKIN to the outside) that takes the lid tower;
#   LID   a TOWER (Ø 2*TOWER_R) hanging from the lid down to the seat plane, fused into the solid lid corner. Its end
#         face is the bearing RING around a PIT (PIT_D x PIT_H) that takes the plastic a heat-set insert pushes out;
#         from the pit floor a PILOT hole for thread-forming the M4 directly into the plastic, which can later be
#         drilled out to INSERT_D for an M4 heat-set insert. The ring's inner edge stays outside anything the drill,
#         the insert or its melt bulge touches.
# The lid is too thin above the parting (5.1 mm) for a screw receptacle, hence the seat plane lies BELOW the board
# (Z_SEAT), the towers reach down past the board edge, and the clamping force goes ring-on-column straight down to the
# floor. The outer walls stop SEAT_GAP short of the lid at the parting, so the lid always seats on the four rings.
SCREW_D = 4.0                  # M4
HEAD_D, HEAD_K = 7.0, 4.0      # ISO 4762 / DIN 912 M4: head Ø7.0 x 4.0 (max)
SCREW_L = 16.0                 # recommended: M4 x 16 (ISO 4762 / ISO 7380 / DIN 7985) -- works direct-threaded and
                               # with inserts without washers; length_table() gives the range (owner: as many lengths
                               # as possible should fit -> deep counterbore + deepest blind pilot + optional washers)
SCREW_L_TOL = 0.65             # +- length tolerance allowed for in the checks (ISO 4762 M4 x 16..30: js16 = +-0.65)
HEADS = {"ISO 4762 socket head": (7.0, 4.0), "ISO 7380 button head": (7.6, 2.2), "DIN 7985 pan head": (8.0, 3.1)}
WASHER_T, WASHER_D = 0.8, 9.0  # DIN 125-A M4 washer, the spacer that makes longer screws fit
LENGTHS = [12, 14, 16, 18, 20, 22, 25, 28, 30, 35]   # standard M4 lengths around the range (DIN 912 / ISO 4762 series;
                                                     # ISO 7380 / DIN 7985 are stocked in 12, 16, 20, 25, 30, 35)
CLR_D = 4.6                    # clearance hole through the base column (generous: M4 medium is 4.5)
CB_D = 9.6                     # counterbore: socket Ø7.0, button Ø7.6, pan Ø8.0 heads and DIN 125 washers (Ø9.0)
CB_DEPTH = 9.65                # deep: the head sits high, so M4 x 14 still engages 8 mm (3.5 mm of column stays
                               # between head and seat to clamp); longer screws stack washers in the counterbore
PILOT_D = 3.5                  # pilot hole for thread-forming an M4 machine screw directly into PETG/PLA
INSERT_D = 5.6                 # drill-out for an M4 heat-set insert: ruthex M4x8.1 hole Ø5.6 (OD 6.3, wall min 2.1),
                               # Tappex Multisert 001M4 hole Ø5.4-5.9 (L 8.5, boss Ø10.9, wall 2.5)
INSERT_OD = 6.3                # insert knurl Ø (ruthex M4x8.1)
INSERT_L = 8.5                 # longest insert planned for (Tappex 001M4 8.5; ruthex 8.1)
INSERT_DRILL = 11.25           # drill-out depth at full Ø below the pit floor (the 118 deg tip goes 1.7 mm further,
                               # to 1.2 mm under the display face)
PIT_D, PIT_H = 8.4, 2.5        # pit at the tower end: insert OD 6.3 + room for the melt bulge, 2.5 mm deep
TOWER_R = 7.0                  # lid tower: ring Ø8.4 -> Ø14.0 = 2.8 mm wide; 4.2 mm wall around the insert hole
SOCKET_CLR = 0.3               # tower in its base socket, radial
SKIN = 2.0                     # base skin outside the socket (W/E and N/S faces of the corner block)
TOWER_IN = 0.2                 # tower surface to the cavity plane (the board edge is GAP further in)
Z_SEAT = -9.0                  # seat plane: tower ring on the base column (below the board ledge + corbel, z >= -4.4)
SEAT_GAP = 0.1                 # outer walls at the parting stop this short of the lid: the rings carry the clamping
PILOT_SKIN = 1.2               # lid plate left above the pilot's blind end: as deep as the lid allows (3 layers)
REST_T = 2.6                   # board-rest plate beside each tower (inside the cavity, under the board edge)
CORNER_IN_R = 1.0              # concave vertical edges where a corner block meets the N/S wall
COL_X = [OX0 + SKIN + SOCKET_CLR + TOWER_R, OX1 - SKIN - SOCKET_CLR - TOWER_R]
COL_Y = {'S': IY0 - TOWER_IN - TOWER_R, 'N': IY1 + TOWER_IN + TOWER_R}
COLUMNS = [(x, COL_Y[s], s) for s in ('S', 'N') for x in COL_X]
COL_OUT = TOWER_R + SOCKET_CLR + SKIN          # column axis -> outer face of the corner block
EY0, EY1 = COL_Y['S'] - COL_OUT, COL_Y['N'] + COL_OUT     # envelope in y (the corner blocks)
BLOCK_X = [(OX0, COL_X[0] + COL_OUT), (COL_X[1] - COL_OUT, OX1)]
Z_PIT = Z_SEAT + PIT_H                         # pit floor = pilot mouth = where an insert sits flush
Z_CB = Z_base_out + CB_DEPTH                   # counterbore floor = screw head bearing face
Z_TIP = Z_CB + SCREW_L                         # screw tip, nominal
Z_PILOT_TOP = Z_lid_out - PILOT_SKIN           # blind end of the pilot
Z_DRILL_TOP = Z_PIT + INSERT_DRILL             # drill-out (full Ø) for an insert
DRILL_CONE = (INSERT_D / 2) / math.tan(math.radians(59.0))   # 118 deg twist-drill point beyond that
CLEAR_MIN = 1.0                # screw tip to the pilot end, nominal (covers the +-0.65 length tolerance)
CLEAR_MIN_INS = 0.8            # screw tip to the drilled end, nominal (the drill point cone adds ~0.5 beyond it)
ENGAGE_OK, ENGAGE_MIN = 8.0, 6.0   # direct thread: >= 8 ok, 6..8 short (light use), < 6 not usable
BRIDGE_L = 0.2                                 # sacrificial bridge layers (one print layer each)
# ---- board clamp: crush bumps on the lid ribs take up the board-thickness tolerance ----
RIB_LIFT = 0.4                 # rib body stops this far above the display face ...
BUMP_L, BUMP_W = 2.0, 0.8      # ... and only short bumps reach down to it (they crush, the lid seats on the walls)
BUMP_X = [30.0, 40.0, 50.0, 60.0, 70.0]

GREY = (0.78, 0.80, 0.83)
BLUE = (0.30, 0.45, 0.70)

leds = G["leds"]
mods = G["mods"]
jy_w = sorted({j["y"] for j in JACKS if j["side"] == "W"})
jy_e = sorted({j["y"] for j in JACKS if j["side"] == "E"})


def _tall_b_side_edge(x_from, x_to):
    """Nearest edge of display-side parts that reach the chimney walls (top above TUBE_WIN_Z - 0.1),
    LEDs and jacks excluded, between two x positions (searching from x_from towards x_to)."""
    lo, hi = min(x_from, x_to), max(x_from, x_to)
    xs = [(p["bbox"][0][0] if x_to > x_from else p["bbox"][1][0]) for r, p in PARTS.items()
          if not r.startswith(("J", "D")) and p["bbox"][0][2] > -0.2 and p["bbox"][1][2] > TUBE_WIN_Z - 0.1
          and lo < (p["bbox"][0][0] + p["bbox"][1][0]) / 2 < hi]
    return (min(xs) if x_to > x_from else max(xs)) if xs else x_to


_LED_COL_W = min(d["x"] for d in leds)
_LED_COL_E = max(d["x"] for d in leds)
FET_IN_W = _tall_b_side_edge(_LED_COL_W, 35.0)     # FET column E of the W LED column
FET_IN_E = _tall_b_side_edge(_LED_COL_E, 65.0)


def box(x0, x1, y0, y1, z0, z1):
    return Pos((x0 + x1) / 2, (y0 + y1) / 2, (z0 + z1) / 2) * Box(abs(x1 - x0), abs(y1 - y0), abs(z1 - z0))


def round_face(solid, which, r, what):
    """Fillet every edge of the lowest ('bottom') or highest ('top') face of a still-solid block."""
    f = solid.faces().sort_by(Axis.Z)[0 if which == "bottom" else -1]
    try: return fillet(f.edges(), r)
    except Exception as e:
        raise SystemExit("%s fillet R%.1f failed: %s" % (what, r, e))


def jack_cyl(xc, yc):
    """Horizontal (X-axis) cylinder for one jack barrel opening."""
    return Pos(xc, yc, JACK_AX_Z) * Rot(0, 90, 0) * Cylinder(radius=JACK_R, height=8.0)


def usb_cutout():
    """(x0, x1, y0, y1, z0, z1): the visible C3 USB-C opening in the N wall (mouth + PORT_CLR)."""
    (x0, _, z0), (x1, _, z1) = USB
    return (x0 - PORT_CLR, x1 + PORT_CLR, IY1 - 0.2, OY1 + 0.2, z0 - PORT_CLR, z1 + PORT_CLR)


def _plug_box(mouth, y0, y1):
    (x0, _, z0), (x1, _, z1) = mouth
    xc, zc = (x0 + x1) / 2, (z0 + z1) / 2
    return (xc - PLUG_W / 2 - PLUG_CLR, xc + PLUG_W / 2 + PLUG_CLR, y0, y1, zc - PLUG_H / 2 - PLUG_CLR, zc + PLUG_H / 2 + PLUG_CLR)


def switch_slot():
    """(x0, x1, y0, y1, z0, z1): the visible switch opening (actuator + full E-W travel + PORT_CLR)."""
    (x0, _, z0), (x1, _, z1) = ACT
    return (x0 - SW_TRAVEL - SW_SLOT_XCLR, x1 + SW_TRAVEL + SW_SLOT_XCLR, IY1 - 0.2, OY1 + 0.2, z0 - PORT_CLR, z1 + PORT_CLR)


def usb_recess():
    """Outer recess around the C3 USB-C, centred on its MOUTH, for the plug overmold: the plug seats
    fully although the mouth sits inside the 3 mm wall."""
    return _plug_box(USB, USB_C3["front_y"] + USB_RECESS_LEFT, OY1 + 0.2)


def switch_recess():
    """Outer finger recess around the switch knob: its floor sits SW_PROUD behind the knob tip, so the
    knob always stands out enough for a fingertip (the 5MS1 knob itself reaches 0.3 mm past the wall)."""
    (x0, _, z0), (x1, y1, z1) = ACT
    xc, zc = (x0 + x1) / 2, (z0 + z1) / 2
    floor = min(OY1, y1 - SW_PROUD)
    assert floor > IY1 + 0.8, "finger recess would leave < 0.8 mm of wall"
    return (xc - SW_FINGER_W / 2, xc + SW_FINGER_W / 2, floor, OY1 + 0.2, zc - SW_FINGER_H / 2, zc + SW_FINGER_H / 2)


def port_notches():
    """[(notch, lid-tab, tab-relief or None)] for the N-wall ports that stick INTO the wall (C3 USB-C,
    switch actuator). The base is notched from the opening's bottom up to the parting (the board drops
    in with them already in the wall); the lid carries a tab that fills the notch back down to the
    opening's top. Where the USB-C mounting legs reach into the wall above the mouth, the tab is
    relieved there, so from outside the opening stays snug around the mouth."""
    out = []
    for (x0, x1, y0, y1, z0, z1), legs in ((usb_cutout(), USB_C3), (switch_slot(), None)):
        notch = (x0, x1, y0, y1, z0, PART + 0.02)
        tab = (x0 + TAB_CLR, x1 - TAB_CLR, IY1, OY1, z1, PART + 0.3)
        relief = None
        if legs and legs["legs_y_max"] is not None and legs["legs_y_max"] > IY1 - PORT_CLR:
            relief = (x0, x1, IY1 - 0.1, legs["legs_y_max"] + PORT_CLR, z1 - PORT_CLR - 0.3, legs["legs_z_max"] + PORT_CLR)
        out.append((notch, tab, relief))
    return out


# The antenna bulkhead sits W of the switch, between the hold-up caps (x 21..29, 11.5 mm tall) and the switch's
# finger recess (the NE corner block takes the wall E of the USB-C); the regulators behind the wall there are only
# ~2.3 mm tall, far above the pigtail (z -14).
ANT_X = 38.0


def _hex_prism(cx, cz, y0, y1, af):
    """Hexagonal prism along Y, flats top/bottom (the top flat bridges when printed base-down)."""
    w = af * 1.3
    h = Pos(cx, (y0 + y1) / 2, cz) * Box(w, abs(y1 - y0), af)
    for a in (60, 120):
        h = h & (Pos(cx, (y0 + y1) / 2, cz) * Rot(0, a, 0) * Box(w, abs(y1 - y0), af))
    return h


def _y_cyl(cx, cz, y0, y1, d):
    return Pos(cx, (y0 + y1) / 2, cz) * Rot(90, 0, 0) * Cylinder(radius=d / 2, height=abs(y1 - y0))


def sma_hole():
    """Through-hole for the SMA thread: teardrop (45 deg roof, prints without support; the washer covers
    the tip), or a D-hole once the flat is confirmed."""
    r = SMA_HOLE_D / 2
    y0, y1 = IY1 - SMA_BOSS_T - 0.1, OY1 + 0.1
    h = _y_cyl(ANT_X, ANT_Z, y0, y1, SMA_HOLE_D)
    if SMA_SEAT_Y < OY1:
        h = h + _y_cyl(ANT_X, ANT_Z, SMA_SEAT_Y, OY1 + 0.1, SMA_SPOT_D)
    if SMA_USE_DFLAT:
        top = ANT_Z - SMA_THREAD_D / 2 + SMA_FLAT + 0.15
        return h & box(ANT_X - r - 1, ANT_X + r + 1, y0, y1, ANT_Z - r - 1, top)
    return h + Pos(ANT_X, (y0 + y1) / 2, ANT_Z + r / 2 ** 0.5) * Rot(0, 45, 0) * Box(r, y1 - y0, r)


def sma_boss():
    """Inner pillar (the wall thickening) from the base floor up past the hex pocket."""
    zt = ANT_Z + (SMA_HEX_AF + SMA_HEX_CLR) / 2 + 2.0
    return box(ANT_X - SMA_BOSS_W / 2, ANT_X + SMA_BOSS_W / 2, IY1 - SMA_BOSS_T, IY1 + 0.01, Z_base_in - 0.01, zt)


def sma_hex_pocket():
    return _hex_prism(ANT_X, ANT_Z, IY1 - SMA_BOSS_T - 0.1, IY1 + 0.01, SMA_HEX_AF + SMA_HEX_CLR)


def sma_pigtail_model():
    """1:1 model of the bulkhead end (Taoglas CAB.011 dims) in its mounted position, for the viewer
    and the fit check: thread, rear hex, crimp sleeve, washer, nut."""
    yi, yo = IY1, SMA_SEAT_Y
    m = _y_cyl(ANT_X, ANT_Z, yi, yi + SMA_THREAD_L, SMA_THREAD_D)
    m = m + _hex_prism(ANT_X, ANT_Z, yi - SMA_HEX_L, yi, SMA_HEX_AF)
    m = m + _y_cyl(ANT_X, ANT_Z, yi - SMA_HEX_L - SMA_SLEEVE_L, yi - SMA_HEX_L, SMA_SLEEVE_D)
    m = m + _y_cyl(ANT_X, ANT_Z, yo, yo + SMA_WASHER_T, SMA_WASHER_D)
    m = m + _hex_prism(ANT_X, ANT_Z, yo + SMA_WASHER_T, yo + SMA_WASHER_T + SMA_NUT_T, SMA_NUT_AF)
    m.label = "sma_pigtail"
    return m


def sma_antenna_model():
    """the kit's hinged 2.4 GHz rod antenna (SMA male) screwed onto the bulkhead and folded up vertical --
    typical 2 dBi rubber-duck dims (coupling nut 8 AF x 7, hinge, Ø10 x ~95 mm rod); display only"""
    y0 = SMA_SEAT_Y + SMA_WASHER_T + SMA_NUT_T
    nut = _hex_prism(ANT_X, ANT_Z, y0 + 0.2, y0 + 7.2, 8.0)
    hinge = _y_cyl(ANT_X, ANT_Z, y0 + 7.2, y0 + 15.0, 9.0)
    yc = y0 + 11.0
    rod = Pos(ANT_X, yc, ANT_Z + 4.5 + 45.0) * Cylinder(radius=4.9, height=90.0)
    from build123d import Sphere
    tip = Pos(ANT_X, yc, ANT_Z + 4.5 + 90.0) * Sphere(radius=4.9)
    m = nut + hinge + rod + tip
    m.label = "antenna"
    return m


def sma_keepout():
    """(x0,x1,y0,y1,z0,z1) that must stay free inside the base: hex + sleeve + the cable bend."""
    r = max(SMA_HEX_AF * 2 / 3 ** 0.5, SMA_SLEEVE_D) / 2 + 0.5
    y_end = IY1 - SMA_HEX_L - SMA_SLEEVE_L
    return (ANT_X - r - 1.0, ANT_X + r + 1.0, y_end - SMA_BEND_R - 1.0, IY1, ANT_Z - r - 1.0, ANT_Z + r + 1.0)


def led_window(d):
    x, y = d["x"], d["y"]
    if x < 30:      # W column: between the jack bodies and the FET column
        x0 = max(x - 3.0, JACK_IN_W + TW + 0.5); x1 = min(x + 3.5, FET_IN_W - TW - 0.35)
        y0, y1 = y - WIN_HY, y + WIN_HY
    elif x > 70:    # E column
        x0 = max(x - 3.5, FET_IN_E + TW + 0.35); x1 = min(x + 3.0, JACK_IN_E - TW - 0.5)
        y0, y1 = y - WIN_HY, y + WIN_HY
    else:           # the two status heads (y +-3.0: the chimney wall clears U10, the level shifter, north of them)
        x0, x1 = x - 3.0, x + 3.0; y0, y1 = y - 3.0, y + 3.0
    return x0, x1, y0, y1


def window_plug(d):
    """The printed clear window plug for LED d, IN PLACE (assembly frame): a body that fills the 2 mm pocket
    (minus WIN_PLUG_CLR per side, top flush with the lid) resting on the WIN_FIT ledge of the light tube, and a
    WIN_SPIGOT deep spigot into the tube that centres it. Printed separately, visible (top) face on the bed."""
    x0, x1, y0, y1 = led_window(d)
    c, s = WIN_FIT - WIN_PLUG_CLR, WIN_SPIGOT_CLR
    body = box(x0 - c, x1 + c, y0 - c, y1 + c, Z_lid_out - WIN_DEPTH, Z_lid_out)
    spig = box(x0 + s, x1 - s, y0 + s, y1 - s, Z_lid_out - WIN_DEPTH - WIN_SPIGOT, Z_lid_out - WIN_DEPTH + 0.01)
    p = body + spig
    p.label = "window_" + d["ref"]
    return p


def _overlaps(b, x0, x1, y0, y1):
    (a0, b0, _), (a1, b1, _) = b
    return a0 < x1 and a1 > x0 and b0 < y1 and b1 > y0


def ledge():
    """Perimeter ledge the board rests on (F face down), notched wherever a part hangs over it."""
    z0, z1 = ZF - 1.2, ZF
    zc = z0 - LEDGE                                    # 45 deg corbel under the ledge: prints without a flat overhang
    led = box(IX0, IX1, IY0, IY1, z0, z1) - box(IX0 + LEDGE, IX1 - LEDGE, IY0 + LEDGE, IY1 - LEDGE, z0 - 0.1, z1 + 0.1)
    cav = loft([Plane.XY.offset(zc - 0.01) * Pos((IX0 + IX1) / 2, (IY0 + IY1) / 2) * Rectangle(IX1 - IX0 + 0.02, IY1 - IY0 + 0.02),
                Plane.XY.offset(z0 + 0.01) * Pos((IX0 + IX1) / 2, (IY0 + IY1) / 2)
                * Rectangle(IX1 - IX0 - 2 * LEDGE - 0.02, IY1 - IY0 - 2 * LEDGE - 0.02)])
    led = led + (box(IX0, IX1, IY0, IY1, zc, z0 + 0.01) - cav)
    z0 = zc                                            # the notches below cut ledge AND corbel
    for r, p in PARTS.items():
        (px0, py0, pz0), (px1, py1, _) = p["bbox"]
        if pz0 >= ZF - 0.02:
            continue                                   # doesn't reach below the board
        inner = px0 > IX0 + LEDGE + 0.5 and px1 < IX1 - LEDGE - 0.5 and py0 > IY0 + LEDGE + 0.5 and py1 < IY1 - LEDGE - 0.5
        if not inner:      # notch the ledge right through to the wall on the side(s) the part is near
            nx0 = IX0 - 0.1 if px0 < IX0 + LEDGE + 0.5 else px0 - 0.5
            nx1 = IX1 + 0.1 if px1 > IX1 - LEDGE - 0.5 else px1 + 0.5
            ny0 = IY0 - 0.1 if py0 < IY0 + LEDGE + 0.5 else py0 - 0.5
            ny1 = IY1 + 0.1 if py1 > IY1 - LEDGE - 0.5 else py1 + 0.5
            led = led - box(nx0, nx1, ny0, ny1, z0 - 0.1, z1 + 0.1)
    return led


# ================================================================= OUTLINE + SCREW COLUMNS
def outline(z0, z1):
    """The case block between z0 and z1: the 104 mm wide main block plus the four corner blocks that carry the screw
    columns; vertical edges rounded (convex RCORNER, concave CORNER_IN_R)."""
    s = box(OX0, OX1, OY0, OY1, z0, z1)
    for bx0, bx1 in BLOCK_X:
        s = s + box(bx0, bx1, EY0, OY0 + 0.01, z0, z1) + box(bx0, bx1, OY1 - 0.01, EY1, z0, z1)
    s = s.clean()
    conc = {(round(x, 3), round(y, 3)) for x in (BLOCK_X[0][1], BLOCK_X[1][0]) for y in (OY0, OY1)}
    ez = s.edges().filter_by(Axis.Z)
    cv = [e for e in ez if (round(e.center().X, 3), round(e.center().Y, 3)) not in conc]
    cc = [e for e in ez if (round(e.center().X, 3), round(e.center().Y, 3)) in conc]
    assert len(cc) == 4 and len(cv) == 8, "outline: %d concave / %d convex vertical edges" % (len(cc), len(cv))
    s = fillet(cv, RCORNER)
    ez = s.edges().filter_by(Axis.Z)
    cc = [e for e in ez if any(abs(e.center().X - x) < 1e-3 and abs(e.center().Y - y) < 1e-3 for x, y in conc)]
    return fillet(cc, CORNER_IN_R)


def _zcyl(x, y, r, z0, z1):
    return Pos(x, y, (z0 + z1) / 2) * Cylinder(radius=r, height=z1 - z0)


def base_column_cuts(x, y):
    """Everything cut from the base at one column: counterbore from the bottom face, the two sacrificial bridge
    layers (a CLR_D slot across the counterbore, then a CLR_D square: each layer bridges onto the one below, so the
    step needs no support), the clearance hole up to the seat, and the socket for the lid tower above the seat."""
    c = _zcyl(x, y, CB_D / 2, Z_base_out - 0.1, Z_CB)
    c = c + box(x - CB_D / 2 - 0.01, x + CB_D / 2 + 0.01, y - CLR_D / 2, y + CLR_D / 2, Z_CB - 0.01, Z_CB + BRIDGE_L)
    c = c + box(x - CLR_D / 2, x + CLR_D / 2, y - CLR_D / 2, y + CLR_D / 2, Z_CB - 0.01, Z_CB + 2 * BRIDGE_L)
    c = c + _zcyl(x, y, CLR_D / 2, Z_CB - 0.01, Z_SEAT + 0.01)
    c = c + _zcyl(x, y, TOWER_R + SOCKET_CLR, Z_SEAT, PART + 1.0)
    # the socket is open to the cavity: a wall between it and the cavity would taper to a sliver at the tower
    yi = IY1 - 0.01 if y > 50 else IY0 + 0.01
    xa = min(x - TOWER_R - SOCKET_CLR, IX0) if x < 50 else x - TOWER_R - SOCKET_CLR   # flush with the W/E wall face
    xb = x + TOWER_R + SOCKET_CLR if x < 50 else max(x + TOWER_R + SOCKET_CLR, IX1)
    c = c + box(xa, xb, min(yi, y), max(yi, y), Z_SEAT, PART + 1.0)
    return c


def board_rest(x, y):
    """Where the socket opens the wall, the board edge rests on a plate standing on the floor (instead of the ledge):
    from the W/E wall to past the socket; below the seat fused into the column, above it SOCKET_CLR off the tower;
    fused to the floor, the column and both ends."""
    x0 = IX0 - 0.01 if x < 50 else x - TOWER_R - SOCKET_CLR - 0.4
    x1 = x + TOWER_R + SOCKET_CLR + 0.4 if x < 50 else IX1 + 0.01
    xe = x + TOWER_R + SOCKET_CLR if x < 50 else x - TOWER_R - SOCKET_CLR      # the open side of the socket
    if y > 50:
        return box(x0, x1, IY1 - REST_T, IY1 + 0.3, Z_base_in - 0.01, Z_SEAT) + \
            box(x0, x1, IY1 - REST_T, IY1 + TOWER_IN - SOCKET_CLR, Z_SEAT - 0.01, ZF) + \
            box(xe - 0.01 if x < 50 else xe - 0.4, xe + 0.4 if x < 50 else xe + 0.01, IY1 - REST_T, IY1 + 0.3,
                Z_base_in - 0.01, ZF)                  # tab into the wall beyond the socket: fused there too
    return box(x0, x1, IY0 - 0.3, IY0 + REST_T, Z_base_in - 0.01, Z_SEAT) + \
        box(x0, x1, IY0 - TOWER_IN + SOCKET_CLR, IY0 + REST_T, Z_SEAT - 0.01, ZF) + \
        box(xe - 0.01 if x < 50 else xe - 0.4, xe + 0.4 if x < 50 else xe + 0.01, IY0 - 0.3, IY0 + REST_T,
            Z_base_in - 0.01, ZF)


def lid_tower(x, y):
    """The lid's receptacle tower: from the seat plane up into the solid lid corner (fused there)."""
    return _zcyl(x, y, TOWER_R, Z_SEAT, PART + 0.5)


def lid_tower_cuts(x, y):
    """the pit at the tower end and the blind pilot hole above it"""
    return _zcyl(x, y, PIT_D / 2, Z_SEAT - 0.1, Z_PIT) + _zcyl(x, y, PILOT_D / 2, Z_PIT - 0.01, Z_PILOT_TOP)


def screw_model(x, y):
    """ISO 4762 M4 x SCREW_L in place (head on the counterbore floor), for the checks."""
    m = _zcyl(x, y, HEAD_D / 2, Z_CB - HEAD_K, Z_CB) + _zcyl(x, y, SCREW_D / 2, Z_CB - 0.01, Z_TIP)
    m.label = "screw"
    return m


def insert_model(x, y):
    """M4 heat-set insert (envelope Ø INSERT_OD x INSERT_L) flush with the pit floor, for the checks."""
    m = _zcyl(x, y, INSERT_OD / 2, Z_PIT, Z_PIT + INSERT_L)
    m.label = "insert"
    return m


def length_table():
    """For every standard length: washers needed (0..), tip, engagement and bottom clearance -- direct thread-forming
    in the pilot and in an M4 heat-set insert. Rows: dict(L, direct=(n, eng, clear, status), insert=(...))."""
    z_ins = Z_PIT + INSERT_L
    out = []
    for L in LENGTHS:
        row = dict(L=L)
        for mode, top, cmin in (("direct", Z_PILOT_TOP, CLEAR_MIN), ("insert", Z_DRILL_TOP, CLEAR_MIN_INS)):
            n = 0
            while Z_CB - n * WASHER_T + L > top - cmin:
                n += 1
            tip = Z_CB - n * WASHER_T + L
            eng = (tip - Z_PIT) if mode == "direct" else (min(tip, z_ins) - Z_PIT)
            full = ENGAGE_OK if mode == "direct" else INSERT_L - 0.5
            st = "ok" if eng >= full else ("short" if eng >= ENGAGE_MIN else "no")
            fits = {h: n * WASHER_T + k <= CB_DEPTH for h, (d, k) in HEADS.items()}   # head + washers in the counterbore
            row[mode] = dict(n=n, tip=tip, eng=eng, clear=top - tip, status=st, heads=fits)
        out.append(row)
    return out


def screw_specs():
    """numbers for the checks / report"""
    return dict(
        tip=Z_TIP, engage_direct=Z_TIP - Z_PIT, engage_direct_min=Z_TIP - SCREW_L_TOL - Z_PIT,
        tip_to_pilot_end=Z_PILOT_TOP - Z_TIP, tip_to_drill_end=Z_DRILL_TOP - Z_TIP,
        insert_top=Z_PIT + INSERT_L, engage_insert_min=min(Z_TIP - SCREW_L_TOL, Z_PIT + INSERT_L) - Z_PIT,
        drill_point=Z_DRILL_TOP + DRILL_CONE, skin_over_drill=Z_lid_out - (Z_DRILL_TOP + DRILL_CONE),
        ring_w=TOWER_R - PIT_D / 2, ring_area=math.pi * (TOWER_R ** 2 - (PIT_D / 2) ** 2),
        wall_insert=TOWER_R - INSERT_D / 2, wall_pilot=TOWER_R - PILOT_D / 2,
        pit_margin=(PIT_D - INSERT_OD) / 2, tower_len=PART - Z_SEAT, base_col_h=Z_SEAT - Z_base_out,
        cb_wall=COL_OUT - CB_D / 2, head_recess=CB_DEPTH - HEAD_K, grip=Z_SEAT - Z_CB,
        socket_skin=SKIN, envelope_y=EY1 - EY0, bulge=EY1 - OY1, block_w=BLOCK_X[0][1] - BLOCK_X[0][0])


# ================================================================= BASE
def build_base():
    b = outline(Z_base_out, PART - SEAT_GAP)                       # block up to (just below) the parting, rounded
    b = round_face(b, "bottom", RBOTTOM, "base bottom edge")        # the parting-line edge stays sharp
    b = b - box(IX0, IX1, IY0, IY1, Z_base_in, PART + 0.01)        # hollow
    b = b + ledge()
    # shiplap on the N and S walls only (the W/E walls butt-joint at the parting; their jack
    # half-holes would chop a lip into slivers). Recess the inner WLAP so the lid lip fills it.
    c = LAP_CLR
    b = b - box(LAP_X0 - c, LAP_X1 + c, IY1, IY1 + WLAP + c, LAP_LO - c, PART + 0.02)        # N
    b = b - box(LAP_X0 - c, LAP_X1 + c, IY0 - WLAP - c, IY0, LAP_LO - c, PART + 0.02)        # S
    # N-wall ports: notches open to the parting + the outer plug / finger recesses
    for notch, _, _ in port_notches():
        b = b - box(*notch)
    b = b - box(*usb_recess())
    b = b - box(*switch_recess())
    # antenna SMA bulkhead: inner pillar (thickening) with the hex pocket + the thread hole
    b = b + sma_boss()
    b = b - sma_hex_pocket()
    b = b - sma_hole()
    # jack LOWER half-holes (base keeps z<PART)
    for y in jy_w: b = b - jack_cyl(-1.5, y)
    for y in jy_e: b = b - jack_cyl(101.5, y)
    # screw columns: counterbore + bridge layers + clearance hole + the socket for the lid tower
    for x, y, _s in COLUMNS:
        b = b - base_column_cuts(x, y)
    for x, y, _s in COLUMNS:
        b = b + board_rest(x, y)
    b.label = "base"
    return b


# ================================================================= LID
def clamp_ribs():
    """N/S board-clamp ribs (press the display face, fused to the top plate), bridged over any
    display-side part in their path."""
    out = []
    for (cy0, cy1) in [(0.6, 2.6), (97.4, 99.4)]:
        rib = box(25.0, 75.0, cy0, cy1, ZB + RIB_LIFT, Z_lid_in + 0.8)
        yc = (cy0 + cy1) / 2
        for bx_ in BUMP_X:
            rib = rib + box(bx_ - BUMP_L / 2, bx_ + BUMP_L / 2, yc - BUMP_W / 2, yc + BUMP_W / 2, ZB, ZB + RIB_LIFT + 0.1)
        for p in PARTS.values():
            (px0, py0, pz0), (px1, py1, pz1) = p["bbox"]
            # anything that rises above the display face here -- display-side parts AND the leads / legs of
            # through-hole parts mounted on the battery side (F1, SW1 poke ~1.1-1.4 mm through the board)
            if pz1 > ZB + 0.01 and _overlaps(p["bbox"], 25.0 - 0.4, 75.0 + 0.4, cy0 - 0.4, cy1 + 0.4):
                rib = rib - box(px0 - 0.4, px1 + 0.4, py0 - 0.4, py1 + 0.4, ZB - 0.1, pz1 + 0.4)
        out.append(rib)
    return out


def build_lid():
    l = outline(PART, Z_lid_out)
    l = round_face(l, "top", RTOP, "lid top rim")                  # the parting-line edge stays sharp
    l = l - box(IX0, IX1, IY0, IY1, PART - 0.01, Z_lid_in)          # hollow under the top plate
    # shiplap lip on the N and S walls only (fills the base recess); W/E butt-joint at the parting
    l = l + box(LAP_X0, LAP_X1, IY1, IY1 + WLAP, LAP_LO, PART + 0.3)         # N lip (overlaps cap -> fuse)
    l = l + box(LAP_X0, LAP_X1, IY0 - WLAP, IY0, LAP_LO, PART + 0.3)         # S lip
    # filler tabs that close the N-wall port notches down to the openings
    for _, tab, _ in port_notches():
        l = l + box(*tab)
    for _, _, relief in port_notches():
        if relief: l = l - box(*relief)
    l = l - box(*usb_recess())
    l = l - box(*switch_recess())
    # jack UPPER half-holes (lid keeps z>PART)
    for y in jy_w: l = l - jack_cyl(-1.5, y)
    for y in jy_e: l = l - jack_cyl(101.5, y)
    for rib in clamp_ribs():
        l = l + rib
    # light-tube chimneys (fingers down into the base cavity) + 2mm window pockets
    for d in leds:
        x0, x1, y0, y1 = led_window(d)
        tube = box(x0 - TW, x1 + TW, y0 - TW, y1 + TW, TUBE_Z0, Z_lid_in + 0.8)    # overlap top plate -> fuse
        for r, p in PARTS.items():                 # a low part under the tube wall: notch the wall over it only
            (px0, py0, pz0), (px1, py1, pz1) = p["bbox"]
            if r == d["ref"] or pz1 <= TUBE_Z0 - 0.2 or pz0 < -0.2 or pz1 > 2.2:
                continue
            if px0 < x1 + TW + 0.3 and px1 > x0 - TW - 0.3 and py0 < y1 + TW + 0.3 and py1 > y0 - TW - 0.3 \
                    and not (px0 > x0 and px1 < x1 and py0 > y0 and py1 < y1):
                tube = tube - box(px0 - 0.3, px1 + 0.3, py0 - 0.3, py1 + 0.3, TUBE_Z0 - 0.01, pz1 + 0.3)
        l = l + tube
        l = l - box(x0, x1, y0, y1, TUBE_Z0 - 0.01, Z_lid_out + 0.01)
        l = l - box(x0 - WIN_FIT, x1 + WIN_FIT, y0 - WIN_FIT, y1 + WIN_FIT, Z_lid_out - WIN_DEPTH, Z_lid_out + 0.01)
    # screw receptacle towers (down to the seat plane), with the pit and the pilot hole
    for x, y, _s in COLUMNS:
        l = l + lid_tower(x, y)
    for x, y, _s in COLUMNS:
        l = l - lid_tower_cuts(x, y)
    l.label = "lid"
    return l


def _self_check():
    # window pockets + printed plugs: printable webs, a real ledge, the spigot inside the tube opening
    import itertools
    pk = [(x0 - WIN_FIT, x1 + WIN_FIT, y0 - WIN_FIT, y1 + WIN_FIT) for x0, x1, y0, y1 in map(led_window, leds)]
    web = min(max(b[0] - a[1], a[0] - b[1], b[2] - a[3], a[2] - b[3]) for a, b in itertools.combinations(pk, 2))
    assert web >= 0.9, "window pockets only %.2f mm apart (>= 2 print lines needed)" % web
    assert WIN_FIT - WIN_PLUG_CLR >= 0.15, "window plug ledge %.2f mm" % (WIN_FIT - WIN_PLUG_CLR)
    assert WIN_SPIGOT_CLR >= 0.1, "window plug spigot clearance %.2f mm" % WIN_SPIGOT_CLR
    for d in leds:                                        # LED body >= 0.30 inside its (narrower) window
        x0, x1, y0, y1 = led_window(d)
        (bx0, by0, _), (bx1, by1, _) = B3[d["ref"]]["bbox"]
        assert min(bx0 - x0, x1 - bx1, by0 - y0, y1 - by1) >= 0.299, "LED %s too close to its window edge" % d["ref"]
    # ---- screw columns ----
    sp = screw_specs()
    assert sp["ring_w"] >= 2.5, "bearing ring only %.2f mm wide" % sp["ring_w"]
    assert sp["pit_margin"] >= 1.0, "pit leaves only %.2f mm around the insert for its melt bulge" % sp["pit_margin"]
    assert PIT_H >= 2.0, "pit only %.1f mm deep" % PIT_H
    assert sp["wall_insert"] >= 3.0, "tower wall around the insert hole %.2f mm" % sp["wall_insert"]
    assert CB_D >= HEAD_D + 1.2 and CB_DEPTH >= HEAD_K + 0.6, "counterbore too tight for the ISO 4762 head"
    assert CLR_D >= SCREW_D + 0.5, "clearance hole %.1f" % CLR_D
    assert sp["engage_direct_min"] >= 8.0, "direct thread engagement %.2f mm (min, short screw)" % sp["engage_direct_min"]
    assert sp["tip_to_pilot_end"] - SCREW_L_TOL >= 1.0, "a long screw bottoms out in the pilot"
    assert sp["tip_to_drill_end"] >= CLEAR_MIN_INS and sp["tip_to_drill_end"] - SCREW_L_TOL >= 0.5, \
        "with an insert a long screw bottoms out in the drill-out"
    assert sp["engage_insert_min"] >= INSERT_L - 0.7, "a short screw engages only %.2f mm of the insert" % sp["engage_insert_min"]
    lt = {r["L"]: r for r in length_table()}
    assert lt[int(SCREW_L)]["direct"]["n"] == 0 and lt[int(SCREW_L)]["insert"]["n"] == 0, "SCREW_L needs washers"
    assert lt[int(SCREW_L)]["direct"]["status"] == "ok" and lt[int(SCREW_L)]["insert"]["status"] == "ok", "SCREW_L"
    assert Z_DRILL_TOP >= Z_PIT + INSERT_L + 1.0, "drill-out not deeper than the insert"
    assert sp["skin_over_drill"] >= 1.2, "drill point leaves only %.2f mm under the display face" % sp["skin_over_drill"]
    assert PILOT_SKIN >= 1.2 and SKIN >= 1.6 and sp["cb_wall"] >= 3.0, "column skins"
    assert Z_SEAT < ZF - 1.2 - LEDGE - 1.0, "seat plane must lie below the board ledge + corbel"
    assert Z_SEAT - Z_CB >= 3.0 + 2 * BRIDGE_L, "less than 3 mm of column between head and seat"
    assert CB_D >= WASHER_D + 0.5 and CB_D >= max(d for d, k in HEADS.values()) + 1.0, "counterbore too narrow"
    for x, y, side in COLUMNS:      # every column fully outside the cavity (the board drops in / the lid drops on)
        assert (y - TOWER_R >= IY1 + 0.19) if side == 'N' else (y + TOWER_R <= IY0 - 0.19), "tower in the cavity"
        assert x - COL_OUT >= OX0 - 1e-6 and x + COL_OUT <= OX1 + 1e-6, "column past the W/E face"
    feats = [("USB-C plug recess", usb_recess()), ("switch finger recess", switch_recess()),
             ("USB-C plug", _plug_box(USB, IY1, EY1 + 10)),
             ("SMA washer seat", (ANT_X - SMA_SPOT_D / 2, ANT_X + SMA_SPOT_D / 2, SMA_SEAT_Y - 1.0, OY1,
                                  ANT_Z - SMA_SPOT_D / 2, ANT_Z + SMA_SPOT_D / 2)),
             ("antenna", (ANT_X - 5.0, ANT_X + 5.0, IY1, EY1 + 15, Z_base_out, Z_lid_out + 90))]
    feats += [("port notch", n) for n, _t, _r in port_notches()]
    for bx0, bx1 in BLOCK_X:
        for what, f in feats:
            assert f[1] + 1.0 < bx0 - CORNER_IN_R or f[0] - 1.0 > bx1 + CORNER_IN_R, \
                "corner block x%.1f..%.1f within 1 mm of the %s" % (bx0, bx1, what)
    for r, p in PARTS.items():       # nothing under the board reaches the board-rest plates (0.5 mm)
        for (a0, b0, c0), (a1, b1, c1) in (p.get("meshes") or {"": p["bbox"]}).values():
            for x, y, _s in COLUMNS:
                q = board_rest(x, y).bounding_box()
                assert not (a0 < q.max.X + 0.5 and a1 > q.min.X - 0.5 and b0 < q.max.Y + 0.5 and b1 > q.min.Y - 0.5
                            and c0 < q.max.Z - 0.01), "%s is within 0.5 mm of a board-rest plate" % r
    for r, p in PARTS.items():       # nothing of the board reaches the corner blocks (per sub-mesh: real shapes)
        for (a0, b0, _), (a1, b1, _) in (p.get("meshes") or {"": p["bbox"]}).values():
            for bx0, bx1 in BLOCK_X:
                for y0, y1 in ((EY0, IY0), (IY1, EY1)):
                    assert not (a0 < bx1 and a1 > bx0 and b0 < y1 + 0.2 and b1 > y0 - 0.2), \
                        "%s reaches into a screw corner block" % r
    # ---- antenna ----
    free = SMA_THREAD_L - SMA_WALL - SMA_WASHER_T - SMA_NUT_T
    assert free >= SMA_MATE_MIN, "SMA: only %.2f mm thread left for the antenna (wall %.1f)" % (free, WALL)
    kx0, kx1, ky0, ky1, kz0, kz1 = sma_keepout()
    bz1 = ANT_Z + (SMA_HEX_AF + SMA_HEX_CLR) / 2 + 2.0
    for r, p in PARTS.items():       # pigtail end + cable bend and the pillar must not touch any part
        for (x0, x1, y0, y1, z0, z1), what in (((kx0, kx1, ky0, ky1, kz0, kz1), "pigtail keep-out"),
                                               ((ANT_X - SMA_BOSS_W / 2, ANT_X + SMA_BOSS_W / 2, IY1 - SMA_BOSS_T,
                                                 IY1, Z_base_in, bz1), "SMA pillar")):
            (a0, b0, c0), (a1, b1, c1) = p["bbox"]
            assert not (a0 < x1 + 0.3 and a1 > x0 - 0.3 and b0 < y1 + 0.3 and b1 > y0 - 0.3
                        and c0 < z1 + 0.3 and c1 > z0 - 0.3), "%s hits %s" % (what, r)
    assert ANT_Z + SMA_SPOT_D / 2 < ZF - 1.2 - 0.5, "SMA spot face reaches the board ledge"
    assert ANT_Z - SMA_SPOT_D / 2 > Z_base_out + RBOTTOM + 0.5, "SMA spot face on the rounded bottom edge"


def hardware():
    """the bought screws (and, as an option, inserts) in place: [(label, shape)]"""
    return [("screw_%s%d" % (s, i), screw_model(x, y)) for i, (x, y, s) in enumerate(COLUMNS)], \
           [("insert_%s%d" % (s, i), insert_model(x, y)) for i, (x, y, s) in enumerate(COLUMNS)]


def main():
    _self_check()
    base = build_base(); base.color = Color(*GREY)
    lid = build_lid(); lid.color = Color(*BLUE)
    for part, name in ((base, "base"), (lid, "lid")):
        n = len(part.solids())
        assert n == 1, "%s is %d solids (something floats)" % (name, n)
    export_step(base, os.path.join(HERE, "of_base.step")); export_stl(base, os.path.join(HERE, "of_base.stl"))
    export_step(lid, os.path.join(HERE, "of_lid.step")); export_stl(lid, os.path.join(HERE, "of_lid.stl"))
    export_step(Compound(label="enclosure", children=[base, lid]), os.path.join(HERE, "of_assembly.step"))
    sma = sma_pigtail_model(); sma.color = Color(0.85, 0.68, 0.25)
    export_step(sma, os.path.join(HERE, "of_sma_pigtail.step"))       # bought part, NOT printed (viewer / fit check)
    export_stl(sma, os.path.join(HERE, "of_sma_pigtail.stl"))
    ant = sma_antenna_model(); ant.color = Color(0.07, 0.07, 0.08)
    export_step(ant, os.path.join(HERE, "of_antenna.step"))           # bought part (C3 kit), display only
    screws, inserts = hardware()
    scr = Compound(label="screws", children=[s for _, s in screws])
    export_step(scr, os.path.join(HERE, "of_screws.step")); export_stl(scr, os.path.join(HERE, "of_screws.stl"))
    ins = Compound(label="inserts", children=[s for _, s in inserts])
    export_stl(ins, os.path.join(HERE, "of_inserts.stl"))             # optional inserts (check only)
    u, s = usb_cutout(), switch_slot()
    sp = screw_specs()
    print("enclosure v3: base + lid STEP/STL ->", HERE)
    print("  envelope %.1f x %.1f x %.1f mm (main block %.1f x %.1f, + 4 screw corner blocks %.1f mm wide, %.1f mm proud "
          "of the N/S walls); parting z=%.2f (jack axis), lid ceiling z=%.2f, base floor z=%.2f"
          % (OX1 - OX0, EY1 - EY0, Z_lid_out - Z_base_out, OX1 - OX0, OY1 - OY0, sp["block_w"], sp["bulge"], PART,
             Z_lid_in, Z_base_in))
    print("  jack holes Ø%.1f W%d+E%d ; light chimneys %d (columns %.1f-%.1f mm wide)"
          % (2 * JACK_R, len(jy_w), len(jy_e), len(leds), *(lambda w: (min(w), max(w)))(
              [led_window(d)[1] - led_window(d)[0] for d in leds if not 30 < d["x"] < 70])))
    print("  C3 USB-C (programming) x%.2f..%.2f z%.2f..%.2f ; switch knob slot x%.2f..%.2f z%.2f..%.2f"
          % (u[0], u[1], u[4], u[5], s[0], s[1], s[4], s[5]))
    print("  antenna SMA bulkhead (N wall) x%.2f z%.2f: hole Ø%.2f %s, hex pocket %.1f AF in a %.0fx%.0f mm inner pillar,"
          " %.2f mm thread left for the antenna" % (ANT_X, ANT_Z, SMA_HOLE_D, "D-flat" if SMA_USE_DFLAT else "teardrop",
          SMA_HEX_AF + SMA_HEX_CLR, SMA_BOSS_W, SMA_BOSS_T, SMA_THREAD_L - SMA_WALL - SMA_WASHER_T - SMA_NUT_T))
    print("  W/E walls %.2f mm (flush with the jack barrels), N/S %.1f between the corner blocks; parting edges sharp"
          % (WALL_WE, WALL))
    print("  screws: 4 x M4x%.0f (ISO 4762 / ISO 7380 / DIN 7985) from below at x %s, y %.2f / %.2f; counterbore Ø%.1f x %.1f, clearance Ø%.1f, "
          "seat z %.1f (walls %.2f short of the lid at the parting)" % (SCREW_L, [round(x, 2) for x in COL_X],
          COL_Y['S'], COL_Y['N'], CB_D, CB_DEPTH, CLR_D, Z_SEAT, SEAT_GAP))
    print("  lid towers Ø%.1f x %.1f long: pit Ø%.1f x %.1f, ring %.1f wide (%.0f mm2), pilot Ø%.1f to z %.2f, drill-out "
          "Ø%.1f x %.2f for M4 inserts; direct engagement %.1f mm (min %.1f), tip %.1f below the pilot end"
          % (2 * TOWER_R, sp["tower_len"], PIT_D, PIT_H, sp["ring_w"], sp["ring_area"], PILOT_D, Z_PILOT_TOP, INSERT_D,
             INSERT_DRILL, sp["engage_direct"], sp["engage_direct_min"], sp["tip_to_pilot_end"]))
    print("  lengths (washers DIN 125 %.1f): " % WASHER_T + "; ".join(
        "M4x%d %s%s/%s%s" % (r["L"], r["direct"]["status"], "+%dW" % r["direct"]["n"] if r["direct"]["n"] else "",
                             r["insert"]["status"], "+%dW" % r["insert"]["n"] if r["insert"]["n"] else "")
        for r in length_table()))


if __name__ == "__main__":
    main()
