# OpenFireworks node: DMX / RDM interface (draft v0.2, 2026-12-26)

Status: **draft v0.2, implemented in the node firmware; bench-tested on one node, SAFE (2026-12-27)**; see
"Firmware implementation notes" at the end. This is the contract between the OpenFireworks node firmware and
controllers such as LuxDMX, QLC+ or grandMA3. Change it here first, then on both sides.

## Transport
- **Art-Net 4** (UDP 6454) and **sACN / E1.31** (UDP 5568), **unicast to the node IP only**. Frames that arrive as
  broadcast (Art-Net) or multicast (sACN) are ignored for safety and fire, so a light universe sent to everyone can't
  reach the fire channels. ArtPoll and RDM may still come by broadcast.
- The **fleet master** receives (it is the node on the external WiFi / hotspot) and forwards to the other nodes over
  the mesh. Every node has its own start address in the universe. Universe configurable, **default Art-Net 100 / sACN
  101**: not 0, which LuxDMX boxes and most lights use.
- The node answers **ArtPoll** with an ArtPollReply (one per node the master represents, or one per node that is
  itself on the network), Status1 bit 1 "RDM capable", style ST_NODE.

## DMX footprint: 26 channels, personality 1

| Offset | Function | Values |
|---|---|---|
| 1 | Safety | Valid only in **153–204** (60–80 %). Everything else = not valid. |
| 2 | Safety key | Valid only at exactly **90** (0x5A). Everything else = not valid. |
| 3–26 | Fire J1 … J24 | Fires on a **rising edge**: from < 26 (10 %) to ≥ 128 (50 %). Once per edge. |

Rules:
- **The safety is valid only while channel 1 is in its window AND channel 2 is exactly 90, both together, stable
  for ≥ 1 s.** Short-gap exception: if the safety was valid less than 10 s ago (a pause, a few lost frames), it is
  valid again after **3 consecutive valid frames (≥ 100 ms)** instead of 1 s; after 10 s or more the full 1 s applies. The key on channel 2 is there because 60–80 % on channel 1 alone is an ordinary dimmer level: a light
  patched over the node's address, or a light universe arriving by broadcast, must never make the safety valid.
- A fire channel fires only while the safety is valid **and** the node is armed. DMX never arms: arming is only in the
  node's web UI / USB (owner decision 2026-12-26). The controller only holds the safety and fires.
- A fire channel that is already ≥ 128 when the safety becomes valid is ignored until it has been < 26 once.
- No frame for 2 s: DMX fires are not accepted until frames return (no disarm; anomaly event).
- Two senders on the same universe: sACN priority first. Among senders with frames in the last 2 s, the safety is
  valid only if **every one of them** sends a valid safety and key (any sender at 0 closes it, "lowest wins");
  fire channels are LTP. Anomaly event.

## RDM (E1.20 over Art-Net: ArtTodRequest / ArtTodControl / ArtTodData / ArtRdm)
- **UID:** manufacturer ID **0x7FF0** (ESTA prototype range 0x7FF0–0x7FFF), device ID = low 32 bits of the node's
  birth serial.
- **DEVICE_INFO:** device model ID **0x0001** ("OpenFireworks node v2, 24 ch"), product category
  PRODUCT_CATEGORY_ATMOSPHERIC_PYRO **0x0402** (E1.20 table A-5 has no EFFECT_PYRO), footprint 26, personality 1 of 1, sensor count 28.
- **Supported PIDs:** DEVICE_INFO, SUPPORTED_PARAMETERS, DEVICE_MODEL_DESCRIPTION, MANUFACTURER_LABEL
  ("OpenFireworks"), DEVICE_LABEL (= node name, GET/SET), SOFTWARE_VERSION_LABEL, DMX_START_ADDRESS (GET/SET),
  IDENTIFY_DEVICE (GET/SET: head LED blinks), SENSOR_DEFINITION, SENSOR_VALUE, STATUS_MESSAGES, and the
  manufacturer PID PYRO_STATUS below.
- While the node is **ARMED**, SET of DMX_START_ADDRESS and DEVICE_LABEL is refused with NACK reason
  NR_WRITE_PROTECT (**0x0004**, ANSI E1.20 table A-17; 0x0008 is NR_PACKET_SIZE_UNSUPPORTED), so the address can't move during a show. IDENTIFY stays allowed.

### PYRO_STATUS (manufacturer PID 0x8001, GET only)
Everything a controller's live view needs in one round trip instead of 28 SENSOR_VALUE GETs over the mesh.
Response parameter data, 32 bytes, big-endian:

| Bytes | Field |
|---|---|
| 0 | State (as sensor 3: 0 SAFE, 1 ARMED, 2 FAULT, 3 SEQ RUNNING) |
| 1–2 | VSYS, mV |
| 3–4 | VFIRE, mV |
| 5 | Chip temperature, °C, signed |
| 6–29 | J1 … J24, one byte each (as sensors 4–27: 0 no plug, 1 match ok, 2 open, 3 short, 4 fired, 5 unknown) |
| 30 | Safety as the node sees it now: 0 not valid, 1 valid |
| 31 | Number of anomaly events since boot (saturates at 255) |

The sensors stay, for generic RDM tools.

### Sensors

| No. | Name | Type / unit | Value |
|---|---|---|---|
| 0 | VSYS | voltage, prefix milli | mV |
| 1 | VFIRE | voltage, prefix milli | mV |
| 2 | Chip temp | temperature, °C | °C |
| 3 | State | other, none | 0 SAFE, 1 ARMED, 2 FAULT, 3 SEQ RUNNING |
| 4–27 | J1 … J24 | other, none | 0 no plug, 1 match ok, 2 open, 3 short, 4 fired, 5 unknown |

### STATUS_MESSAGES
Anomaly events (the node's `ANOMALY …` events) as STATUS_WARNING, FAULT as STATUS_ERROR; status message ID in the
manufacturer range, text via STATUS_ID_DESCRIPTION.

## Guidance for a controller's sequencer (e.g. LuxDMX)
- A pyro cue = "fire J<n> of node <UID / start address> at t". The sequencer drives the fire channel 0 → 255 for
  ≥ 3 DMX frames (≥ 100 ms), then back to 0. Several cues at the same t = several channels in the same frame.
- While a show runs, the sequencer holds the safety channel at **178** (middle of the window) and the key channel at
  **90** from ≥ 1.5 s before the first cue; on stop / pause / end it sets both to 0 at once, in the same frame. On resume after a
  pause of less than 10 s the node accepts fires again after 3 valid frames and 100 ms (measured on arrival; WiFi can
  bunch frames, so put a cue no earlier than **4 frames / 150 ms** after the resume). All fire channels start at 0.
- Before the start it reads PYRO_STATUS (or the RDM sensors): State must be ARMED, and the cue's jack should read "match ok";
  otherwise it warns (it does not have to refuse: owner policy is fire anyway, record anomalies). After the show the
  jack sensors (fired / still ok) tell which cues did not go off.
- Send unicast to the node's IP at a steady rate (≥ 20 fps), not only on changes.

## Changes
- v0.1 (2026-12-26): channel 2 is a safety key (exactly 90) instead of reserved 0; the safety needs channel 1 in
  its window and channel 2 at 90 together.
- v0.2 (2026-12-26): unicast only for safety/fire; default universe Art-Net 100 / sACN 101; with several senders
  every one must send a valid safety; short-gap re-validation (3 frames if valid < 10 s ago); SET of address and
  label refused while ARMED; manufacturer PID PYRO_STATUS 0x8001.
- v0.2 addendum (2026-12-26): decided that DMX never arms; arming stays in the web UI / USB.
- v0.2a (2026-12-26, firmware): NR_WRITE_PROTECT is 0x0004 (E1.20), product category 0x0402; see the notes below.

## Firmware implementation notes (openfireworks_node_v2, dmx.cpp)
- **Off by default.** `dmx on` (USB, or a fleet command `dmx on` to every node) enables it; `dmx universe <artnet>
  <sacn>`, `dmx addr <1..487 | 0 = default>`, `dmx` shows the state. Every node keeps its own settings; the one that
  is master uses its own (send fleet-wide so a new master has the same).
- **Start address:** default 1 + (node number - 1) x 26 (nodes 1..19 fit one universe). Stored on the node itself
  (`dmx addr`, or RDM SET DMX_START_ADDRESS, which the master forwards); the master learns it from the node's STATUS.
- **Unicast only:** Art-Net frames flagged broadcast by the IP stack are ignored (anomaly event); for sACN no multicast
  group is joined, so only unicast arrives.
- **Fire edges per sender:** each sender's own stream must show the < 26 → ≥ 128 edge (a new sender starts with no
  edge history). This is stricter than plain LTP: two senders alternating 0 and 255 cannot produce edges.
- **Senders:** up to 4 tracked; only those with the highest sACN priority count (Art-Net = 100).
- **Fire path:** edges are collected and sent as one fleet command per 40 ms
  (`dmxfire <node>:<hex mask> ...`, ≤ 60 characters, the rest in the next command); a node fires its bits one after
  the other with its pulse setting, source "dmx" in the FIRE event. Not sent within 1 s (mesh command queue full):
  dropped, anomaly event.
- **ArtPollReply:** one reply for the master (port = the universe), not one per node; the TOD lists every present node.
- **STATUS_MESSAGES / QUEUED_MESSAGE:** always empty for now; the anomaly count is in PYRO_STATUS byte 31, the text in
  the node's event log / black box.
- **PYRO_STATUS byte 30** is the master's evaluation of that node's safety (0 again 0.5 s after the last frame).
  PARAMETER_DESCRIPTION (0x0051) describes PID 0x8001.
- **Address / universe while ARMED:** `dmx addr` and `dmx universe` are refused on the node itself too (not only the
  RDM SET); `dmx on|off` always works. An address change resets that node's safety and edge state.
- **Robustness:** a frame shorter than a node's range leaves the missing channels "unknown" (a missing safety/key =
  not valid); packets that waited > 200 ms in the receive queue are dropped; a frame counts as unicast only if it was
  addressed to one of the node's own interface IPs; ≤ 5 nodes per fire command (one node = addressed to it only);
  a new command waits up to 150 ms for the previous one to be dispatched.
- **Update order:** the new STATUS record is 114 bytes; an old master drops it, so update the master (or the whole
  fleet) first.
- Senders are told apart by IP + UDP port (+ the sACN CID). Sequence numbers are not checked.
- **Gaps in the stream:** the safety is evaluated only when a frame arrives; a gap does not end the valid streak.
  - Gap **≤ 2 s** (no frame from any sender for at most 2 s, measured on arrival, checked every ~20 ms): the next
    frame with a valid safety + key is valid **at once** (the streak continues), and the senders keep their edge
    history. An invalid frame in between ends the streak as usual.
  - Gap **> 2 s**: all state is reset. The next valid frames need the short-gap rule (3 frames + 100 ms, because the
    safety was valid < 10 s ago) or else 1 s. Every sender counts as new: a fire channel must be seen < 26 in its
    stream before a ≥ 128 edge fires.
  - With several senders, a sender that sends nothing for 2 s drops out of the "all senders" safety check.
  - A sequencer that treats every gap > 0.3 s like a resume (cue ≥ 150 ms later) is on the safe side.
- **Coalescing edges:** pending fires are a bit mask per node. Edges on the same jack that arrive before the
  pending mask is sent (≤ 40 ms batches, longer while the mesh command queue is busy), from one or several senders,
  give **one** fire command. Edges after it was sent give a second command, but the node refuses a jack that has
  already fired (FIRE refused, "already fired"), unless the operator set an override for that jack in the web UI.
- **ArtPollReply names:** Short Name `OpenFireworks` (exactly, NUL-padded); Long Name
  `OpenFireworks fleet master #<node number> (<nodes> nodes)`. A Short Name starting with "OpenFireworks" identifies a
  pyro master.
- **Invalid frame, then valid frames without a gap:** the invalid frame ends the streak. If the safety was valid
  < 10 s before, the new streak needs 3 frames + 100 ms (short-gap rule), otherwise 1 s.
- **"Already fired" is cleared** only when the plug is removed (the node sees the jack go from plugged to "no plug")
  or by a reboot; disarm + re-arm does **not** clear it. The web UI override allows one more shot on that jack.
- **A sender that was silent > 2 s** loses its slot and counts as new when it returns, even while others kept
  sending: its fire channels must be seen < 26 before a ≥ 128 edge fires. (Up to that point it is still part of the
  "all senders" check.)
- A node is used for DMX only once this master has its STATUS (after a master change ~1 s); nodes whose 26-channel
  ranges overlap are both ignored (anomaly event).
- Fire commands: the master keeps two command bodies; a new DMX fire command waits while both still have undelivered
  targets (an unreachable node delays the next cue up to 1 s, then it is dropped with an anomaly event).
- **Older nodes** (STATUS without the DMX fields): jacks report 5 (unknown), VSYS/VFIRE 0, default address.
