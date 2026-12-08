# OpenFireworks enclosure (v3 clamshell, screwed from below)

Two 3D-printed parts, **base** + **lid** (STEP + STL here; `of_assembly.step` = both), generated from
the **real board** — every opening and clearance comes from the parts' KiCad 3D models, not from
footprint courtyards. Check views: `fit_plan.png` (top view), `fit_sections.png` (sections through
the USB-C, the switch, a jack, an LED chimney, a screw column and the whole case) and `renders/screw_section.png`
(the screw column in detail).

## Pipeline (all generated — re-run after any board or enclosure change)

| step | command | output |
|---|---|---|
| 1 footprints | `python3 enclosure/extract_board_geom.py` (system python, needs pcbnew) | `board_geom.json` |
| 2 real 3D board | `tools/cadenv/bin/python enclosure/board_model.py` | `viewer/pcb.glb` + `board_3d.json` |
| 3 enclosure | `tools/cadenv/bin/python enclosure/gen_enclosure.py` | `of_base/of_lid .step/.stl`, `of_assembly.step`, `of_screws.step/.stl` + `of_inserts.stl` + `of_sma_pigtail.step/.stl` (bought parts, for the checks) |
| 4 viewer assets | `tools/cadenv/bin/python enclosure/viewer/make_assets.py` | `viewer/base/lid/windows/leds/antenna/screws.glb` |
| 5 fit check | `tools/cadenv/bin/python enclosure/check_fit.py` (~5 min) | PASS/FAIL report + `fit_*.png` |
| 5a screw check | `tools/cadenv/bin/python enclosure/check_screws.py` (~1 min, CAD booleans) | numbers + ok/FAILED + `renders/screw_section.png` |
| 5b print package | `tools/cadenv/bin/python enclosure/print/make_print.py`, then `enclosure/print/check_print.py` (slices + gates) | `print/plate0..2 .3mf/.stl` (print orientation, multi-head layout) — see `print/PRINT_SETTINGS.md` |
| 6 hero renders (GPU) | `blender -b -P enclosure/blender/render.py` | `renders/hero_*.png` |
| 6b README showcase (GPU) | `blender -b -P enclosure/blender/showcase.py` (~20 min) + `node tools/render/shoot_viewer.mjs` | `renders/showcase_*.jpg`, `renders/viewer_open.jpg` |

This runs on a desktop that is in use: run steps 2–6 capped and one at a time, e.g.
`systemd-run --user --scope -q -p MemoryMax=3G -p CPUQuota=200% nice -n 19 <command>`.

## Orientation — the board is turned over, not mirrored
The 24 channel LEDs + 2 status heads are on the board **bottom (B.Cu)** and emit away from it, so the
**B.Cu side is the display face and points UP**; holder, modules, C3 USB-C and switch are on the
**top (F.Cu)** and hang **down into the deep base**. `z = 0` is the display face, the F face is at
`z = -1.6`.

Enclosure frame = looking down on the display face, N wall at the top: **`x_enc = 100 − x_kicad_board`,
`y_enc = y_board`** — a 180° rotation about the board's N-S axis. (Until 2026-11-14 the case was built
in top-view x with B.Cu up, i.e. for the **mirror image** of the board, and the viewer mirrored the
PCB to match, so it *looked* right on screen. Physically the USB-C and switch holes were on the wrong
side of the N wall — and the USB-C hole was also 7.6 mm off, placed on the module's pin-1 anchor
instead of its connector. All fixed; `check_fit.py` guards it.)

## Design
- **Clamshell, parting plane at the jack nose axis (z = 2.58, from the PJ-320A model).** Each 3.5 mm
  jack opening is a half-hole: the lower semicircle in the base, the upper in the lid. **Holes Ø5.2 for
  the Ø5.0 PJ-320A nose = 0.1 mm play** (owner's spec 2026-11-15: parts that pass through a wall get
  only 0.1 mm, `FIT_CLR`). The **W/E walls (1.6 mm = nose 2.0 − board gap 0.4) end flush with the nose
  ends**, so a plug whose body is wider than the hole still seats on the nose. The lid drops straight
  down; nothing slides over the jacks.
- **North wall, two openings** (seen from the front with the display up: the switch west of the
  USB-C):
  - **C3 USB-C — programming only** (respin 3 runs on 4 × AA; the SuperMini's 5V pin is open). Opening 9.14 × 3.39 mm = the receptacle **mouth** (the shell's front 1 mm — its bounding box
    also holds the mounting legs further back) **+ 0.1 mm all round**, inside an outer **plug recess**
    so a standard overmold (12.35 × 6.5) reaches the mouth.
  - **Main switch SW1 (Light Country 5MS1S102AM6QE, right-angle)**: its 3.86 mm square knob points
    north out of the board edge and through the wall; slot 7.22 × 4.06 mm (knob + 2.16 mm travel +
    **0.6 mm left and right** so the lever never rubs, 0.1 mm top/bottom), inside a 14 × 9 mm **finger
    recess** so the knob stands 2.0 mm proud of the recess floor.
  - Both stick into the wall, so the board **drops in from above**: the base wall is notched from
    below each opening up to the parting and the lid carries a filler **tab** that closes the notch
    down to the opening (relieved over the USB-C mounting legs).
  - **2.4 GHz antenna (SMA bulkhead), on the N wall W of the switch** (x 38.0, z −14, below the board;
    between the hold-up capacitors and the switch's finger recess; the NE corner block takes the wall E of the
    USB-C): the C3 kit's U.FL → SMA-female pigtail (**~5–7 cm** from the C3's U.FL) is
    pushed through from inside (before the board goes in), its rear hex sits in an **8.3 AF hex pocket of
    an inner pillar** (12 × 2 mm, from the floor — the local wall thickening; it also stops the connector
    turning, so screwing the antenna on never twists the U.FL cable), toothed washer + nut outside in a
    Ø11.2 × 0.8 mm spot face (the thread passes 4.0 mm of the 4.8 mm wall). The round hole with one pointed corner is this antenna hole: Ø6.65 **teardrop** (the
    45° roof prints without support; the washer covers the tip) — not a vent. The viewer shows the kit's
    hinged rod antenna folded up (`antenna.glb`, typical rubber-duck dims).
    The hinged rod antenna then folds up vertical. Dimensions from the Taoglas CAB.011 drawing;
    set `SMA_USE_DFLAT = True` for a D-hole once a flat is confirmed on the
    real part. Plug the U.FL onto the module before lowering the board. **Required, not optional:** the
    SuperMini's ceramic antenna end now lies inboard over the board's ground pour (USB-C points out of the
    north edge), so move its RF 0R to the U.FL position and use this external antenna.
- **Board seat**: the board rests F-down on a perimeter ledge, notched right through to the wall
  wherever a part hangs over it (C3, SW1); beside each screw tower (where the socket opens the wall) the board
  edge rests on a 2.6 mm plate standing on the floor instead. The lid's N/S clamp ribs stop 0.4 mm above the
  display face and press it with short **crush bumps** (they take up the board-thickness tolerance, so
  the lid always seats on the screw-column rings); the ribs bridge over anything that rises above the display
  face (incl. the legs of SW1). Board-to-wall gap 0.4 mm.
- **Light windows**: each LED (WS2812B 5050) has a walled chimney (0.9 mm walls from **0.2 mm above the PCB** — 0.15 over the silk, light-tight, and a
  +0.16 mm thick board still lets the lid seat — up into the
  lid) capped by a 2 mm window pocket for a printed clear plug (`window_plug()`: pocket − 0.10 mm per side, resting on
  a 0.2 mm ledge, with a 0.8 mm spigot into the tube that centres it). **Columns 6.0 × 6.4 mm** (2026-11-22: was
  6.8 — leaves a 1.0 mm web between neighbouring pockets instead of a single 0.6 mm print line; LED body still
  0.7 mm inside) (between the jack bodies
  and the FET column, wall 0.35 mm from the FETs), **heads 6.0 × 6.0 mm** (their chimney walls clear U10,
  the level shifter just north of them).
- **Closure: 4 × M4 socket-head screws from below** (owner, 2026-11-29: "screws from below and done"; it replaced the
  snap tongues and press flaps). The board fills the cavity and has no mounting holes (its only NPTH are the 48 jack
  pegs and the 2 holder screws), so the four screw columns stand **outside the board** in **corner blocks** that
  thicken the N and S walls at both ends (18.6 mm wide, 11.5 mm proud of the 5 mm walls; between them the N wall
  keeps its USB-C, switch and antenna ports, and the blocks shield them and the folded antenna).

  ![screw column, two sections](renders/screw_section.png)

  - **Screw:** recommended **M4 × 16**, ISO 4762 / DIN 912 socket head, stainless (TME `M4X16/D912-A4`, see
    `docs/BOM_TME.md`); ISO 7380 button heads and DIN 7985 pan heads fit the same counterbore. M4 × 16 works with the
    thread formed in the plastic and with inserts, without washers. Many other lengths fit too (table below).
  - **Base column:** a deep counterbore **Ø9.6 × 9.65 mm** from the bottom face (wide enough for socket Ø7.0, button
    Ø7.6 and pan Ø8.0 heads and DIN 125 washers Ø9.0; the head bearing face sits at z −12.46, so short screws still
    reach), two 0.2 mm sacrificial bridge layers into the **Ø4.6 clearance hole** (prints floor-down without support),
    **3.5 mm of solid column between head and seat** (it carries the clamping), the column continuing down to the
    floor around the counterbore (≥ 4.5 mm wall), and above the seat plane **z −9.0** (below the board ledge) a socket
    (Ø14.6, 2.0 mm skin) that takes the lid tower. The socket is open to the cavity; beside it the board edge rests on
    a 2.6 mm plate standing on the floor.
  - **Lid tower:** **Ø14**, hangs 11.6 mm from the solid lid corner down to the seat. Its end face is the **bearing
    ring Ø8.4 → Ø14 (2.8 mm wide, 99 mm²)** around a **pit Ø8.4 × 2.5 mm**. From the pit floor a **pilot Ø3.5 ×
    13.0 mm**, blind and as deep as the lid allows (1.2 mm under the display face): the M4 forms its own thread; an
    M4 × 16 engages **10.0 mm** (≥ 9.4 at the short end of its tolerance) and stops 2.9 mm short of the pilot end.
  - **Option, heat-set inserts** (when the formed thread wears out after many openings): drill the pilot out
    **Ø5.6 to 11.25 mm below the pit floor** (13.75 mm from the ring face, full diameter; the drill point then stays
    1.25 mm under the display face — put tape on the drill) and melt in an M4 insert **flush with the pit floor**:
    Tappex Multisert **001M4** (TME `KVT-001M4`, L 8.5, hole 5.4–5.9) or **ruthex M4×8.1** (hole 5.6, OD 6.3,
    3DJake `RUT-GE-M4x81-001`); data in `hw/datasheets/enclosure/`. Plastic the insert pushes out goes into the pit
    (1.05 mm all round), never onto the ring; the tower wall around the insert is 4.2 mm. An M4 × 16 engages the
    whole insert (8.5 mm) and stops 1.2 mm before the drilled end.
  - **Load path:** the outer walls stop **0.1 mm** short of the lid at the parting (`SEAT_GAP`), so the closed lid
    seats on the four rings and the clamping force goes ring-on-column straight down to the floor, never through the
    thin walls. The shiplap lip on the N/S walls still aligns and seals the parting.
  - **Screw lengths** (owner: as many as possible should fit; generated by `check_screws.py` from
    `length_table()`): longer screws get **DIN 125-A M4 washers** (0.8 × Ø9.0, e.g. TME `B4/BN670`) stacked under
    the head in the counterbore, as many as listed; the head + washers must stay inside the counterbore (last
    column). Engagement ≥ 8 mm = ok, 6–8 = short (light use only). The tip clearances are nominal (≥ 1.0 mm to the
    pilot end, ≥ 0.8 mm to the drilled end; the length tolerance is ±0.65 mm).

  | M4 x L | direct: washers | engagement | tip to pilot end | inserts: washers | in insert | tip to drilled end | heads that fit (head + washers in the counterbore) |
  |---|---|---|---|---|---|---|---|
  | 12 | 0 | 6.0 short | 6.9 | 0 | 6.0 short | 5.2 | 4762, 7380, 7985 |
  | 14 | 0 | 8.0 | 4.9 | 0 | 8.0 | 3.2 | 4762, 7380, 7985 |
  | **16** | 0 | 10.0 | 2.9 | 0 | 8.5 | 1.2 | 4762, 7380, 7985 |
  | 18 | 1 | 11.2 | 1.7 | 2 | 8.5 | 0.8 | 4762, 7380, 7985 |
  | 20 | 3 | 11.6 | 1.3 | 5 | 8.5 | 1.2 | 4762, 7380, 7985 |
  | 22 | 6 | 11.2 | 1.7 | 7 | 8.5 | 0.8 | 4762, 7380, 7985 |
  | 25 | 9 | 11.8 | 1.1 | 11 | 8.5 | 1.0 | none -- direct only: 7380 |
  | 28 | 13 | 11.6 | 1.3 | 15 | 8.5 | 1.2 | none |
  | 30 | 16 | 11.2 | 1.7 | 17 | 8.5 | 0.8 | none |
  | 35 | 22 | 11.4 | 1.5 | 24 | 8.5 | 1.4 | none |

    **Usable:** direct thread M4 × 14 … 22 with any of the three head types (M4 × 25 with button heads), M4 × 12
    only for light use; with inserts M4 × 14 … 22. **Recommended: M4 × 16** (no washer, both ways). Instead of a
    washer stack a single printed or bought spacer of the same thickness works as well.
  - **Checks:** `check_screws.py` (one solid each, lid ∩ base = 0, full ring contact, screws clear of the base and
    forming only their thread, inserts only meet the drilled wall, numbers + the section image);
    `check_fit.py` (screws and inserts vs every board part, seat probes).
- Outer edges rounded: vertical corners R4 (R1 where a corner block meets the wall), lid top rim R3, base bottom edge R1. **The two edges that meet
  at the parting line are sharp** (owner's spec): closed, the case reads as one block.
- **Envelope 104.0 × 133.8 × 29.8 mm** (main block 104.0 × 110.8; with the snaps it was 104.0 × 110.8 × 29.8); lid ceiling 0.6 mm over the tallest display-side part (the jack
  bodies, 5.09 mm); base floor 2 mm under the deepest part (the holder, −17.6 mm).

## Fit check (`check_fit.py`) — last result: PASS (2026-11-29, respin-3 board, screw closure)
- **Collisions**: every part's surface (~895 k points at 0.3 mm, all 281 real parts incl. the
  DNP/optional ones) tested against the base and the closed lid with **0.2 mm** clearance (parts that
  pass through a wall, outside the board outline: **0.05 mm**, the 0.1 mm-fit rule): **none**. The only
  contact is the board itself, pressed 0.08 mm by the clamp ribs (KiCad's silk/mask over the nominal
  1.6 mm — inside the ±0.16 mm board-thickness tolerance; that clamp is intended).
- **Assembly**: everything that sticks into a wall (jack noses, USB-C, switch) has a free path from
  above; the lid tabs form the top edge of the USB-C / switch openings (0.1 mm above the connector).
- **Openings**: LED bodies ≥ 0.30 mm inside their windows; jack noses 0.10 mm radial gap; USB-C and
  actuator 0.10 mm all round (actuator over its full travel); SMA thread 0.15 mm radial play.
- **Screws**: the four M4 screws (heads + shanks) and the optional inserts keep ≥ 4.4 mm from every board part;
  the screws are clear of the base; the closed lid sits on all four column rings, the outer walls 0.1 mm below it.
  The CAD-boolean side (formed thread only, insert only meets the drilled wall, 4 × 99 mm² ring contact,
  base ∩ lid = 0, one solid each) is `check_screws.py`: ok.

## Verify against physical parts before printing
The check proves the case fits the **3D models**; these model details still need a physical part:
- **PJ-320A jack**: nose Ø5.0 × 2.0 mm past the board edge, axis 2.5 mm above the board (HCTL drawing;
  with 0.1 mm play a ±0.1 mm part deviation already matters — caliper a sample).
- **ESP32-C3 SuperMini (MINI V1)**: USB-C shell ~2.4 mm past the board edge (photo-derived), mouth
  z −5.8..−2.6 under the board.
- **5MS1S102AM6QE**: the model follows the datasheet (p.88-90); check knob size/height on the part.
- **SMA pigtail**: thread Ø6.35 (1/4"-36), flat?, thread length (11.4 assumed), rear hex 8 AF, nut 8 AF.
- **Screws**: print the fit coupon `print/plate0_fit_coupon.3mf` first (`print/PRINT_SETTINGS.md`) and close it with
  two M4 × 16: the first screw-in forms the thread (snug, not forced); the strip must close without a gap at the
  rings. Pilot too tight / too loose for your filament → `PILOT_D` (3.5; 3.3–3.6). The tower drops into its socket
  with 0.3 mm play (`SOCKET_CLR`).
- The lid prints top-down, so the towers stand upright and grow from the lid plate: print with ≥ 4 perimeters
  (the tower walls and the ring are then mostly solid perimeters).
- **Print**: PETG/ABS. Base bottom face down; **lid top face down** (the window pockets open toward the
  bed, the chimneys and walls grow upward — no support needed). The 26 clear window plugs print **beside the
  lid** on a second head (`print/plate1_lid_windows.3mf`) and are glued in afterwards (clear UV resin / epoxy,
  no CA). **Print package, settings, fit coupon and tuning: `print/PRINT_SETTINGS.md`.**

## Interactive 3D viewer (browser)
`viewer/` — three.js: the real colored PCB inside the case (with the antenna and the 4 M4 case screws), per-LED spot lights shining **up** the
chimneys from each lens (aimed in each LED node's own frame), bright emissive dies on the real WS2812B
5050 lenses (one status head pulsing, 4 channels OFF) under **window plugs lit only by their own LED**:
partly see-through (the die is in direct view from ~55° and steeper), partly a diffuser whose soft hotspot
over the die is visible from every angle; "Window frost" moves the balance (0 glass … 1 milky; default 0.5
≈ printed clear PETG) without screen-space blur, so neighbours never bleed into each other and a window
over a dark LED stays dark. Studio spotlights (warm key, cool rim, white top) with light pools on a dark
floor and faint beams ("Spotlights" slider), bloom on the dies only, soft shadows (the lid shades the board), and a panel to open the case, set base/PCB/lid spacing, light, LEDs, bloom,
enclosure colours, window frost, case opacity and glass edges. The slider values in `index.html` are
the defaults.
- Launch: `viewer/serve.sh` (local http server — GLBs need http, not file://) → http://localhost:8000/
- Rebuild assets after a change: pipeline steps 2 + 4.
- `http://localhost:8000/#bench` prints the GPU time per frame (full / LED lights off / bloom off),
  measured synchronously so it is valid even in a background tab.

## Hero renders (Blender / Cycles)
`blender/render.py` imports the GLB assets (the board keeps KiCad's materials; LED dies emissive),
builds studio lighting and renders assembled + exploded hero shots to `renders/hero_*.png`.
`BL_TEST=1` for one quick frame, `BL_SAMPLES=` / `BL_RES=WxH` to tune. GPU-heavy (~10 min for all 13).

Last rendered 2026-11-29 from the respin-3 board and the screw-closed case (13 shots, `renders/hero_00…12`; showcase and `viewer_open.jpg` the same day).

`blender/showcase.py` reuses that scene setup for the README gallery in the "as printed" look (dark PETG,
frosted windows): bare board top / top-down / underside, the case opened (lid flipped over beside the base),
closed and exploded, 2400×1350 → `renders/showcase_*.jpg`. `tools/render/shoot_viewer.mjs` takes the viewer
screenshot with the case opened (`renders/viewer_open.jpg`; serve `enclosure/viewer` on port 8031 first).
