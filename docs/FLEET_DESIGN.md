# Fleet design: onboarding, mesh, master election, one UI for all nodes

Status: design, 2026-11-28; phases 1–6 (6a: catch-up, access rotation, heap churn; 6b: automatic fleet channel, hotspot,
honest fleet update result) and phase 7 (status LED scheme, fleet-synchronous show start) implemented and tested on 4
ESP32-C3 SuperMini, hardened and soak-tested (see §12–§12g for what the implementation decided). Target: the respin-3 node firmware (`firmware/openfireworks_node_v2`, show build).

## 1. Goals (owner requirements)

1. **Onboarding without USB.** A new node is set up from a phone: one password, nothing else. No host names,
   IP addresses or settings for the user to find out or keep up. A node is open for takeover until its first
   setup (accepted).
2. **All access paths.** The phone joins the nodes' own WiFi, or a node joins the phone's hotspot (the phone
   keeps its internet), or both. The user never picks which node to talk to.
3. **Fleet.** Nodes set up once as a fleet find each other and connect automatically; any subset (3 of 10)
   works perfectly. Every node keeps one clear **number** for life.
4. **Automatic master** chosen from measured link quality (both directions); it may change when conditions
   change a lot, **never while live** (armed / show loaded and running).
5. **One UI** (phone, tablet, PC) controls everything; several clients at once; node status at least 1 Hz.
6. **Transparent mesh view:** who hears whom, with which quality, who is master and why. Present nodes, and
   nodes that were present and are now missing.
7. **Self-healing and alarms:** after the first connection everything just works, repairs itself, and tells
   the user about problems.

Safety invariants of the node firmware stay untouched: the web/mesh layer never drives hardware, it posts
commands to the safety task; arming keeps its self-tests, BOOT confirmation and timeouts; STOP always wins.

## 2. Overview

```
 phone / tablet / PC  ──WiFi──>  any node's AP (same fleet SSID on every node)      ┐
         or                                                                        │ HTTPS UI + API,
 phone hotspot  <──WiFi STA──  master node (only the master joins the hotspot)      ┘ same on every node
                                     │
                    ESP-NOW (Long Range rate), authenticated + encrypted, one fleet channel
                                     │
          node #1 ─── node #2 ─── node #3 ...   link-state mesh, master elected, 1-2 hop relay
```

* **ESP-NOW** carries everything between nodes: hello/link measurement, link-state, election, time sync,
  replicated fleet state, commands, STOP flood, join. It runs on the same channel as the AP (and the hotspot
  STA, when used). Rate: **802.11b 1 Mbit/s** (measured, §12: receiving LR needs the LR protocol bit on the AP
  interface, and that hid the fleet AP from normal stations; LR 250 kbit/s was not better on the desk either).
* **Every node serves the same UI and API.** A client may be connected to any node; that node answers from
  the replicated fleet state and forwards commands to the master over the mesh. With one shared TLS
  certificate and stateless session tokens, a phone that roams between nodes stays logged in.
* **The master** is the single source of truth for the fleet: roster, settings, show, arm state, time base.

## 3. Identity, numbers, fleet secrets

| item | where | notes |
|---|---|---|
| birth serial | each node, NVS, forever | unchanged (identity.cpp) |
| fleet id (32 bit) + fleet secret K (32 B) | every member | created with the fleet; K never leaves a member unencrypted |
| node number 1..99 | every member + roster | assigned by the master at join, **never reused**, kept for life (also across master changes) |
| roster | replicated, versioned | number -> serial, name, joined, last seen, removed flag |
| admin password | replicated | salted PBKDF2 hash (one password for the whole fleet) |
| TLS cert + key | replicated | one EC P-256 cert for the fleet: the browser accepts it once |
| AP SSID + password | replicated | SSID neutral `nodes-XXXX` (XXXX from the fleet id), WPA2, **visible** (see §11) |
| hotspot SSID + password | replicated, optional | used only by the current master |
| settings | replicated | pulse, arm-button rule, names, live lock policy |

Keys derived from K with HKDF-SHA256: `K_mesh` (AES-128-GCM for every ESP-NOW frame), `K_tok` (HMAC for session
and CSRF tokens). Replicated config carries a version counter; the master bumps it, members adopt the highest
version signed by K. A standalone node is a fleet of one: the same code path.

## 4. Onboarding

**First node (creates the fleet).** An unconfigured node opens an **open** AP `node-XXXX-setup` (visible) with
a captive portal: DNS answers everything with 192.168.4.1, a tiny plain-HTTP page on port 80 says "tap to
continue" and links to `https://192.168.4.1/` (the only plain-HTTP content; it carries no data). Configured nodes keep this help on the fleet AP (field test 2026-12-07): port 80 redirects to `https://192.168.4.1/`, DNS answers every name. The HTTPS
setup page asks for one admin password (twice) and optionally the phone hotspot (SSID + password). The WiFi
password of the fleet AP is generated and shown, plus a WiFi QR code for other devices. On "Save" the node
creates the fleet (K, id, cert), takes number 1, and restarts its AP as the fleet AP. The setup page then shows
"join nodes-XXXX with this password" (phones offer to join; the password field is pre-filled by the QR code
on a second device).

**More nodes.** An unconfigured node that hears a fleet (ESP-NOW `JOIN_REQ` beacons on all channels until it
finds one) stays in setup mode and announces itself. The UI shows "New device found: node-ABCD" with an **Add**
button (its status LED blinks white while it is being looked at). Add: the master does X25519 with the new node
(public keys in JOIN_REQ / JOIN_OFFER), sends the fleet bundle encrypted with the ECDH key, assigns the next
number, bumps the roster. The new node stores it and restarts as a member. Without a fleet in range, an
unconfigured node can also create its own fleet via its setup AP (two fleets can later be merged: §8).

**Physical takeover protection after setup.** Factory reset only with physical access: hold BOOT 10 s within
the first 2 minutes after power-on (LED countdown), or the USB command `factoryreset`. A reset node forgets the
fleet (and the fleet shows it as "removed / reset"); "Remove" in the UI does the same remotely.

## 5. Mesh link layer (ESP-NOW)

Frame: `magic, ver, fleet_id, type, src_num, dst_num (0 = all), hop/ttl, seq, payload, GCM tag`; AES-128-GCM
with K_mesh, nonce = src number ‖ low 3 bytes of the sender's AP MAC ‖ 64-bit seq (boot epoch << 32 | counter);
replay window per source (as implemented, §12). JOIN frames (before K is known)
are plain and only carry public keys and serials.

| frame | rate | content |
|---|---|---|
| HELLO | every 250 ms | number, role, master, epoch, uptime, own rx table: per neighbour RSSI (EWMA) + delivery ratio |
| LSA | 1 s, flooded (TTL 3) | link table of the origin (for the full matrix on every node) |
| STATUS | 1 s, to master (relayed) | state, battery, rail, channel classes, faults, temperature, tx/rx counters |
| FLEET | 1 s, master flood | merged status of all nodes + alarms + config version (what the UI shows) |
| SYNC | 250 ms master + 2-way ping per node every 2 s | master time; offset + RTT estimate (target < 1 ms) |
| CMD / ACK | on demand, unicast via route | arm, disarm, fire, scan, seq load/start, settings; ACK + 3 retries |
| STOP | on demand, flood | every node re-broadcasts 3x; de-duplicated by (origin, seq) |
| CFG | on version change | replicated config chunks |
| JOIN_REQ / JOIN_OFFER / JOIN_BUNDLE | join | §4 |

**Link quality.** For each neighbour: RSSI EWMA, delivery ratio (DR) from the HELLO sequence gaps over the last
8 s, both directions (own measurement + the neighbour's report about us). Link cost = ETX = 1 / (DR_fwd ×
DR_rev); quality shown in the UI = 1/ETX (0..1) and RSSI.

**Routing.** Every node holds the full link matrix (LSA flood) and computes shortest ETX paths (Dijkstra, ≤ 16
nodes). Unicast frames go hop by hop; at most 2 relays.

## 6. Master election

Every node computes the same deterministic score from the same link-state database:
`score(n) = max over present nodes m of path ETX(n -> m)` (the graph centre: the best worst-case path), ties by
mean ETX, then lower number. A node with a hardware FAULT or low battery gets a penalty.

* **Takeover rule:** the current master stays while it is present. A challenger replaces it only if its score is
  at least 25 % better for 20 s continuously; the current master then hands over explicitly (epoch + 1).
* **Master lost:** no master HELLO for 1.5 s -> every node elects the best-score present node (epoch + 1); the
  winner announces itself; conflicting announcements resolve to higher epoch, then better score, then lower
  number.
* **Live lock:** while any node is armed, or a show is loaded and not finished, an established master is not replaced
  by a claim of the same or a lower epoch (re-elections after a loss, masters of one and same-epoch splits still
  resolve, owner policy 2026-12-08).
  If the master is lost while live, every armed node **stays armed** (field policy, owner 2026-12-08: fire, record
  anomalies, never shut down) and the UI alarms; a new master is elected among all nodes, armed ones included.
* The UI shows the master and the reason ("#3: best worst-case link 0.91 to all 6 present nodes; #5 would be
  0.87").

## 7. Time base, show, arming, STOP

* Fleet time = master's clock; members keep an offset (2-way ping, median of 8). Cues are (node, channel, t)
  and are pre-loaded into every node; at start the master sends `start at T` (phase 7: T = master fleet time + 1.5 s, §12f), each node fires locally at
  T + t_cue (radio not needed during the show except heartbeat + STOP).
* Arming the fleet: UI -> master -> CMD arm to every present node; each node runs its own pre-arm checks; the
  BOOT confirmation (default on) is one press on **any** node of the fleet (the press is flooded as an event).
* STOP from any client or any node's USB: flooded, every node stops at once (also the master); nodes also stop
  on loss of master heartbeat for 1.5 s while armed.

## 8. Self-healing and alarms

* A node missing for > 3 s is shown as missing (with "last seen"); its return re-syncs config and time.
* Partition: each part elects its own master; on contact the parts merge (higher config version wins; roster
  union; number collisions are impossible because only one master assigns at a time — after a merge of two
  fleets created independently, the joining fleet's nodes are renumbered once and the UI says so).
* Alarms (banner + vibrate on the phone, LED on the nodes): node missing, weak link (quality < 0.6 or RSSI <
  -85 dBm), no route, master changed, clock offset > 5 ms, battery low, node FAULT, config mismatch, hotspot lost.

## 9. Client access and UI

* Fleet AP on every node: same SSID, password, channel; phones roam to the strongest. Max 4 clients per node.
* Hotspot (optional): the master connects as STA; the fleet channel follows the hotspot channel (coordinated
  switch: master announces "channel c at T", all nodes switch together, APs restart on c). mDNS name
  `nodes.local` on the hotspot; the UI also stores the node's hotspot address in the browser and offers it.
* API: `GET /api/fleet` (everything the UI needs), WebSocket `/ws` pushing the fleet state every second (and on
  change), POST commands as today with node number. Several clients: state lives on the master, every client
  sees the same; commands are serialised at the master.
* UI pages: **Fleet** (tiles per number: present/missing/never, role, state, battery, channels, link bar),
  **Mesh** (graph: nodes, links coloured by quality, master marked, reason), **Show** (cues across nodes),
  **Alarms**, **Settings** (password, hotspot, names, add/remove nodes). Mobile first as the node UI today.

## 9a. Firmware updates (OTA) and black box

* **OTA:** two app slots; images carry an ECDSA P-256 signature (key only with the owner, `private/`), checked
  before the boot slot changes; accepted with an admin session, and in setup mode (the signature is the
  protection); never while armed or arming. Later: the master distributes one upload to the whole fleet
  (ESP-NOW chunks, each node verifies the signature itself), nodes update one after another, never live.
* **Black box:** persistent log in its own flash partition (ring over several shows): every pulse (node,
  channel, fleet time, result, sag), arm/disarm/STOP with origin, self-tests, continuity before/after, battery,
  faults, master changes, link quality and clock offset over time. No flash writes while armed (they stall
  the CPU): RAM buffer while armed, written after disarm; the last part also kept in RTC memory (survives a
  reset, not a power loss). The UI collects all nodes' logs via the master into one show timeline, also as a
  download.

## 10. Implementation phases

1. Onboarding of one node: setup AP + captive portal + setup page + BOOT-free creation (owner accepted the
   first-start takeover), fleet identity, factory reset (BOOT 10 s / USB). Fleet of one.
2. ESP-NOW transport: framing, GCM, replay window, HELLO + link measurement, LSA, matrix.
3. Join (X25519) + replicated config + numbers + roster.
4. Election + live lock + routing/relay + time sync + STOP flood + remote commands.
5. UI: fleet, mesh, alarms, multi-client WebSocket.
6. Hotspot STA + channel follow + mDNS.
7. Tests on 4+ C3 (no board needed: the mesh runs while the hardware self-test reports FAULT), soak, RF
   attenuation (distance / shielding) to force master changes, independent reviews.

## 11. Decisions taken (owner may veto)

* The fleet SSID is **visible** (neutral name `nodes-XXXX`, WPA2). A hidden SSID adds no real security (it is
  in every probe request) and makes joining much harder; this replaces the earlier hidden-SSID rule.
* Setup of the first node needs no BOOT press (owner: open for takeover at first start is OK).
* Master loss while live = keep armed and continue the show autonomously (owner, 2026-12-08; was: disarm).

## 12. Implementation notes (phases 2 + 3, 2026-11-28)

What the code (`mesh.cpp`, `identity.cpp`, `net.cpp`; reference: firmware README "Fleet mesh") decided, and
what was measured on 4 C3 SuperMini on a desk (no firing board, every node in FAULT).

* **Keys.** `K_mesh = HKDF-SHA256(K, salt none, info "ofw-mesh-v1")`, 16 bytes. `K_tok` is not used yet
  (sessions are still per node). `K_join = HKDF(X25519 secret, salt = new pub ‖ master pub, "ofw-join-v1")`.
* **Nonce.** Number ‖ 3 MAC bytes ‖ seq; seq = boot epoch (NVS, +1 per boot, verified write; no mesh without
  it) << 32 | counter. Every hop seals anew (a relayed LSA is a new frame of the relay).
* **Frame types.** HELLO 0x01, LSA 0x02, CTL 0x03 (radio test controls), CFG_REQ 0x21, CFG_DATA 0x22,
  JOIN_CMD 0x23, REMOVE_CMD 0x24 (forwarded to the master), OTA_BEGIN/DATA/QUERY/STATE/COMMIT 0x30–0x34
  (fleet update; OTA_DATA is a 1068-byte ESP-NOW v2 frame); plain: JOIN_REQ 0x40, JOIN_OFFER 0x41,
  JOIN_CHUNK 0x42, JOIN_ACK 0x43. All broadcast; dst_num addresses.
* **Fleet time (first step of §7).** Master time = its esp_timer; every HELLO carries a follow-up (hseq +
  send-callback time of an earlier HELLO); members take master − own receive-callback time, median of 8.
  Measured member vs master: −95 … −215 µs median, extremes −353 / +7 µs (common radio events seen by both).
  The module LED (GPIO8) flashes on this clock every 2 s on all nodes (+250 ms master, +500 ms client
  connected; 4 Hz = not synced).
* **Fleet firmware update (§9a, implemented).** One upload (`X-Fleet: 1`) to any member; it streams 1024-byte
  chunks every 20 ms to all members at once, NACK rounds repair, every receiver checks the signature itself,
  all switch at one fleet time 4 s after the last is ready (together: ~3 s fleet outage once; staggering would
  keep the mesh but take n × reboot and mixes firmware versions in one fleet meanwhile). Measured with
  1.33 MB: origin #1 (good links): 38 s after the upload, 1539 frames (3 repair rounds); origin #4 (weaker
  links): 100 s, 4208 frames (a member that missed > 300 chunks gets a full pass again — a finer repair, e.g.
  bitmaps instead of 80 indices, would save most of that).
* **Link measurement.** HELLO every 250 ± 25 ms with the own rx table; delivery ratio from the HELLO sequence
  bitmap over 32 slots (8 s); RSSI EWMA 1/8; present = HELLO in the last 3 s. LSA every 1 s, TTL 3, relayed
  once per (origin, lseq) after 5–40 ms. `/api/mesh` gives every directed link.
* **Master (phase 3 only).** Lowest-numbered present member as each node sees it. On the desk one asymmetric
  link (0.4–0.8 one way, 0.95 the other) made one node see a different master: phase 4 must elect from the
  shared link-state database with both directions (ETX), as §6 says.
* **Replicated config = merge, not replace.** Roster union by number (REMOVED sticky), max next number, the
  password with the higher password version (`FleetIdentity.rsv`), version max + 1 if the merge differs from
  the received config. Found in the test: a password change racing the 1 s config refresh replicated a new
  salt with the old hash (no password matched any more); salt + hash + versions now change in one locked step.
* **Join.** JOIN_REQ is sent on the fixed fleet channel 1 only (the channel search of §4 comes with the hotspot
  channel follow, phase 6). (Phase 6b: the unconfigured node finds the fleet's channel by its AP beacons, §12e.) Candidates are what this node heard (not merged across the fleet). The admin picks
  by serial; the master binds the offer to the 64-bit key fingerprint the admin saw; the new node's setup page
  shows the first 32 bits as the join code to compare. Bundle 1.2–1.3 kB, 7–8 chunks of 180 B, offer to
  stored in 190 ms. Numbers come from `next_num` (never reused: a removed and re-joined node got #5, not #2).
* **Fleet certificate.** Created by #1 at its first configured boot (CN = fleet SSID, SAN 192.168.4.1,
  `nodes-XXXX.local`, `nodes.local`); every member presents it (same SHA-256 fingerprint on all 4 nodes).
* **Task and safety.** Mesh task priority 6 (above the web server: at 4 a TLS handshake / PBKDF2 login delayed
  HELLOs by 1.4 s), task watchdog, callbacks only queue, NVS only through `safety_nvs_begin()` (now a counter,
  so the web server and the mesh can both hold it). A new firmware is confirmed after 30 s of mesh; three crash
  resets in a row start without the mesh.
* **Overhead.** ~7 frames/s sent per node at 4 nodes, own airtime ≈ 0.7 %, mesh CPU ≈ 1.5 %; HTTPS fetch median
  0.65 s with vs 0.63 s without HELLO/LSA (no measurable difference). HTTPS sockets get TCP keep-alive: a
  vanished client's TLS session (~45 kB) blocked new handshakes on a 38 kB-free heap.

**Open (later phases or decisions):**
0. Review findings fixed 2026-11-28 (independent review): over-the-air heap overflow on an unconfigured node
   (offer chunk count not tied to the length), nonce now includes device bytes, config merge instead of
   replace, verified pending config copy, offer rate limit + no reset of a progressing join, epoch write check,
   64-bit key fingerprint, login racing a password change, zero-length GCM, candidate eviction, all radio test
   settings revert. A frozen delivery ratio after two quick resets (new random HELLO seq) was found on the
   boards and fixed (boot epoch = reboot).
1. Merging two independently created fleets (§8): not implemented. Two fleets ignore each other (different
   fleet id and key); a node of fleet B can only move by factory reset + join.
2. Removal does not rekey: a removed member keeps K, can still decrypt, and — since `src_num` is not bound to a
   device key — could spoof another number and push a config (e.g. mark every node removed). Needs a fleet
   rekey on removal (new K sent to the remaining members) or per-node signing keys. (Phase 4: rekey on removal done, §12b; per-frame node signatures still open.)
3. Replay after state loss: a node that rebooted (or evicted a neighbour from its 16-entry table) accepts the
   first replayed frames of a source again. Harmless for HELLO/LSA; commands (phase 4) need freshness (echo
   of the receiver's boot epoch, or the master's time). CTL settings always revert (5 min) meanwhile. (Phase 4: both done, §12b.)
4. Unauthenticated join frames: an attacker can flood JOIN_REQ (candidate table of 8, longest-silent replaced)
   or take over a node that is in setup mode (as with the setup AP, accepted §11). A 64-bit fingerprint is the
   binding; a mismatch of the join code must be checked by the user. (Phase 4: rate limit, §12b.)
5. Sessions are per node (a phone that roams must log in again): stateless tokens with `K_tok`. (Phase 4: done.)
6. Heap: one HTTPS session ~45 kB of ~85 kB free; two parallel TLS sessions do not fit. Smaller mbedtls
   buffers (`MBEDTLS_SSL_IN/OUT_CONTENT_LEN`) need a custom sdkconfig (not possible with the Arduino core
   libraries as shipped). (Phase 4: 36 kB free during a session, §12b.)

## 12b. Implementation notes (phase 4, 2026-11-28)

What `mesh.cpp` (section "phase 4"), `net.cpp`, `safety.cpp` and `identity.cpp` decided; measured on the 4 C3
SuperMini of `nodes-31C9` (all in FAULT). Reference with all numbers: firmware README "Fleet phase 4".

* **Election.** As §6, with these decisions: ETX in integer ×100, a direction below DR 0.1 = no link, paths of
  ≤ 3 hops; penalty ×1.5 FAULT, ×1.5 low battery (multiplicative: all-FAULT keeps the order). A claim =
  (epoch, score, number) fixed when made; better = higher epoch, then lower score, then lower number. Liveness
  of the master spreads in HELLO as "evidence age" (a time stamp that never gets fresher), so "master lost"
  (1.5 s) works for nodes without a direct link to it. Re-election: rank 1 claims at once, rank k after
  k × 0.5 s. **A node that hears nobody claims with epoch 0** (fleet of one) and a claim is adopted only from
  a master reachable over two-way links — found in the test: a node with a dead receiver (drop test 100 %)
  but a working transmitter otherwise won every election with epoch + 1 while its stale link rows still
  looked fine. Only the master decides a takeover, from its own view (views differ with asymmetric links).
  Live lock as §6; "show loaded" = a cue list loaded that has not run yet; an armed node never changes master.
* **Routing.** Next hop in the header `dst`; reliable kinds as ESP-NOW unicast to the neighbour (MAC acks +
  retries), PING/PONG broadcast. Commands: asker → master (retry 400 ms, 4×) → target (retry 300 ms, 4×); ACK
  via the master, RESULT (the events the command produced in the target's safety task) straight back.
* **Fleet time.** 2-way ping every 2 s with follow-up time stamps (send/receive callbacks, so the callback
  latencies cancel); **a least-squares line over the last 8 samples** instead of the median: the crystals differ
  by 13–31 ppm and the median lagged 100–200 µs (found in the test). Fleet time is now carried as fleet time
  (not the master's local time) in every follow-up, so a new master continues the time base (it freezes its
  offset when it takes over). Measured member vs member −57 … +144 µs median, extremes ±0.3 ms.
* **STOP** never waits: flag first, then the flood; taken under the previous key, exempt from the drop test,
  pre-empts the relay queue; flood ids random per boot. 1.8–2.5 ms to every node, handled after 2.5–3.8 ms.
* **BOOT press** of any node: flooded with its fleet time, counted by a node only inside its own pending window
  and only for a press after its request. Untested (no node can arm in FAULT).
* **Fleet record** at 1 Hz (STATUS → master → FLEET flood, 10 nodes per frame, names/faults 1 node per s);
  `/api/fleet` on any node; alarms computed on the answering node from the record + its own link matrix.
* **Sessions** stateless (HMAC under K_tok, CSRF derived), expiry on a fleet session clock (era + seconds in the
  FLEET record): a phone that roams keeps its session; a whole-fleet restart starts a new era (log in again).
* **Key rotation.** Per-member wrap with X25519 between long-term **node keys** (TOFU-pinned per active roster
  number; a joined node's key is its checked join key). Decided against "new key under the old key only": the
  removed node can read the old-key frames, so it would learn the new key. Version in the header `flags`; key
  record version + secret in one NVS blob (atomic). Old key: only STOP and REKEY, 3 s grace, then lagging
  members are helped by any node. No config adoption during a rotation.
* **Replay after reboot.** Sender: the boot epoch already is the high-water mark (2^32 frames per boot).
  Receiver: per-sender highest boot epoch in NVS (raised only from HELLOs stable 10 s, ≤ +100000); within the
  sender's current boot: commands carry the target's boot epoch + fleet time, HANDOVER the old master's boot
  epoch + fleet time, PRESS fleet time.
* **Protocol version stays 1**: the fleet-update frames are unchanged, so a new node can still update an old one
  over the mesh (HELLO/LSA of different firmware generations are not understood by each other: a fleet runs one
  build; the fleet update switches all nodes at once).
* **Heap.** Request buffers on the heap only while used, compact JSON snapshots: 36.1–36.6 kB free during an
  HTTPS session on all 4 nodes (target ≥ 30 kB), lowest since boot 21–28 kB.
* **Independent review (2026-11-28), fixed:** old key accepted for all frame types in the grace windows (a
  removed node could inject a config) → only STOP/REKEY; node-key pins for numbers not in the roster
  (pre-pinning future numbers) → refused; key version + secret not stored atomically → one blob; fleet time
  jump on a new master → offset frozen; key switch waiting on a wrong clock → local deadline ≤ 15 s; STOP lost
  when the relay queue was full / under the old key / by the drop test / by a flood-id collision after a reboot
  → fixed; boot-epoch marks could be poisoned by one forged frame → stable-for-10-s rule; key switch while a
  member is armed → key in RAM, stored after disarm; `millis()` wrap of two timers; armed node could change
  master in the first 10 s; no final timeout for accepted commands; `stop`/`disarm` refused as stale; "cue list
  loaded" live state never ended → ends when the list ran; torn 64-bit press time; K_tok read during a key store;
  rotation could store a key it could not use (out of memory); wrap nonce repeating after 256 rotations →
  random nonce; command length check.

**Open (phase 4):**
1. (Phase 6a: done, §12d.) A removal rotates the mesh key but **not the fleet AP password, the fleet TLS key or the admin password**:
   a removed node could still run an evil-twin AP with the genuine certificate and collect the admin password.
   Rotating them means every phone re-joins the WiFi and accepts a new certificate (owner decision).
2. Node-key pins are trust-on-first-use (on members; the master pins a new node's checked join key): a member
   that knows the fleet key and is present at the moment a new node joins could announce a forged key for it
   before the real one arrives. Pins of the 4 test nodes were made at their first phase-4 boot. A proper fix
   is the key fingerprint in the replicated roster (roster layout change + migration).
3. Members can still spoof each other's numbers (no per-frame node signatures; §12 open point 2): a member can
   forge HELLO/CMD/STOP as another number while it holds the key.
4. Logout ends the session only on the node that served it.
5. Fleet update data is one hop from the origin (not relayed): a node with a weak link to the origin is left
   out (seen once: it kept its firmware and was updated by a single web update). Relay or origin choice by link
   quality: later. (Phase 5: repair of one node, directly or via a relay, §12c.)
6. "Master lost while live → stays armed", the BOOT press from another node and fleet arm need a firing board.
7. JOIN_REQ rate limit untested; airtime of FLEET/NODEKEY floods grows with the node count (4 nodes: 1.4 %).


## 12c. Implementation notes (phase 5, 2026-11-29)

What `webui.h` (page source: `build/fleet_p5/webui_fleet.html`, `gen_webui.py`), `net.cpp`, `tlsdyn.cpp`, `bb.cpp`
and `mesh.cpp` (section "phase 5") decided; measured on the 4 C3 SuperMini of `nodes-31C9` (all in FAULT, no
firing board). Reference: firmware README "Fleet phase 5".

* **Heap was the real limit, not the protocol.** The precompiled mbedtls keeps two 16.7 kB record buffers per TLS
  session for its whole life (no `CONFIG_MBEDTLS_DYNAMIC_BUFFER`, cannot be rebuilt in the Arduino core): one
  session took ~45 kB of ~85 kB. `tlsdyn.cpp` wraps `mbedtls_ssl_setup/handshake/read/write/free/session_reset/
  close_notify/send_alert_message/set_bio` and `mbedtls_calloc` (`-Wl,--wrap`, `build.sh`): handshake buffers
  6 kB in / 4.5 kB out (given to `mbedtls_ssl_setup` directly, so the 33 kB never exist), after the handshake and
  after every read / write without pending data both buffers are freed (the 8-byte incoming record counter that
  mbedtls keeps in the input buffer is saved / restored); a read gets a buffer of exactly the next record
  (header peeked with `MSG_PEEK`), a write one of its record + 340 B. The library checks record sizes only against
  its compile-time 16 kB, so every socket read goes through a guard (the `set_bio` shim): a read that would end
  behind the allocated buffer is refused (the session ends) -- a client can never write past a smaller buffer.
  Sessions are only tracked (small buffers) for TLS 1.2, renegotiation off and a server certificate ≤ 2.8 kB PEM;
  new sessions are refused below 40 kB free heap. Idle session: ~5.5 kB instead of ~45 kB.
* **WebSocket, not SSE.** Both need one persistent TLS session per client, so the heap cost is the same; the
  WebSocket is part of the server (`CONFIG_HTTPD_WS_SUPPORT`), carries the client's keep-alive and a STOP (`s`)
  over the already open session (no 0.6 s handshake first), and the server can drop a slow client. The server of
  the Arduino core answers the upgrade itself and never calls a handler for it (no handshake callback in its
  sdkconfig), so the cookie cannot be checked there: the page fetches a one-time ticket (`GET /api/wsticket`,
  session cookie, 20 s, bound to the token) and sends it as the first frame; a WebSocket without a valid ticket is
  closed after 5 s, and the token is checked again before every push (expiry, logout, password change, key
  rotation). Commands stay POST + CSRF through the master. Push: the fleet record (same JSON as `/api/fleet`)
  every 0.8–1.05 s and at once when the state signature changes (presence, state, live flags, faults, master,
  alarms); built once per tick and sent to every client in the server task (`httpd_queue_work`), 300 ms send
  timeout per WebSocket socket (a slow phone must not hold the server task that also serves STOP). Request
  connections idle for 5 s are closed (each holds a TLS session). The page falls back to polling `/api/fleet`
  every second while the WebSocket is down and reconnects with a new ticket.
* **Alarms** are computed by every node from its view (the phase-4 rules) once per second; a tracker gives each
  alarm an id, keeps 16 (active + history, RAM), clears an alarm only after its condition was gone for 5 s (weak
  link, clock: 60 s; they hover around their limits), and writes raise / clear to the black box. Acknowledged per
  node (`POST /api/alarms/ack`), shared by every client of that node. The page shows a banner on every page, beeps
  three times and vibrates once per new alarm id (at most every 30 s; off by default except on HTTPS, mute button
  in the banner; acknowledging stops it).
* **Black box** (§9a): partition `blackbox` (0x99, 512 kB, 128 sectors of 4 kB) as a ring of records (16-byte
  header: length, type, CRC-16, seq, uptime, fleet time ms; ≤ 112 bytes): boot (reset reason, build, slot, mesh
  boot epoch, records recovered), every event text (with a category), pulse (jack, result, length, VSYS before /
  minimum = sag, source, end reason), STOP with origin, continuity of all 24 channels (scan, at arming, first sweep
  after a disarm), links both directions + clock residual + RTT + master + VSYS + temperature every 60 s, master
  change with reason, alarm raise / clear, fleet era. Every record first goes to a 4 kB ring in RTC memory
  (survives a reset, not a power loss); the mesh task moves it to flash (≤ 8 records per call, every ≥ 1.5 s) only
  while this node is not armed / arming / waiting for BOOT **and no node of the fleet is live** (an erase stalls
  the CPU of a relay too). While live, link records go to the RAM ring only while it is at most half full.
  `GET /api/bb?node=<n>&from=<seq>`: this node from flash + RAM ring; another node over the mesh (`K_BBREQ` /
  `K_BBDATA` routed frames, a page = ≤ 8 frames of whole records; "pending" until it arrived). The page merges
  every node into one timeline (fleet time within one fleet era, else uptime) and downloads JSON / CSV.
* **Fleet update repair (§12b open point 5).** `X-Fleet-Target: n` sends the uploaded image to that node only (the
  origin keeps running); `X-Fleet-Via: m` sends it to relay m first (a present neighbour on the same build), which
  then sends it to n itself (new frame `T_FOTA_RELAY` 0x35, only from the update's origin). The page lists nodes on
  another build with "Update this node" / "Update via #m" (the browser keeps the chosen file). All old frame
  formats unchanged: protocol version stays 1, an old node is updated like before.
* **Join code** is now required and checked by the master (`POST /api/join code=`): the admin types the code from
  the new node's setup page.

**Measured (4 nodes, 2026-11-29):**
* Free heap during an HTTPS session (`/api/diag`): **61.1–61.7 kB on all 4 nodes** (phase 4: 36.1–36.6 kB);
  lowest since boot without load 48.6–50.7 kB.
* 4 WebSocket clients + 1 polling client (a new TLS connection every 2 s) on one node, 60 s, on a member and on
  the master: 1.00–1.10 pushes/s per client, mean interval 0.95–1.01 s, longest 1.07–2.19 s (a TLS handshake of
  another client holds the server task ~0.5 s), 4.9–5.3 kB per push; free heap at push time 36.4–64 kB. Polling:
  29–30 of 30 answered, median 0.61–0.64 s (full handshake each). 4 clients started 3 s apart without the poller:
  4 of 4 stable for 30 s.
* Under that connection churn the **lowest free heap** reached **4.4–7.2 kB** (a TLS handshake, ~25–30 kB, while
  four sessions are open), a few small allocations failed and in some runs one of the four WebSocket clients was
  closed by the node (the page reconnects at once). Without churn the low stays near 37 kB.
* Alarm latency: all frames from #4 dropped by the other nodes (`meshctl rxdrop=100 rxmask=10`): "node missing"
  in the browser of a client on #1 3.9–6.9 s after the drop began (presence timeout 3 s + 1 s tracker + push).
* Black box: flush 1.4–4.6 ms, 33–37 ms with a sector erase; collected over HTTPS: own node 487 records/s, other
  nodes over the mesh 105–113 records/s (24 records per page); seq order verified.
* Fleet update with phase-5 traffic: 33.6–37 s after the upload (2–4 rounds); repair of one node: direct 38 s;
  via a relay 37 s to the relay + 45 s from the relay to the target. The origin now answers status polls during
  the upload.
* Web page: 53 kB, streamed from flash in 3 kB pieces, 0.7 s including the TLS handshake.

**Open (phase 5):**
1. (Phase 6a: fixed, §12d: min 27.8 kB.) Connection churn (many new TLS handshakes while 4 clients are connected) still drives the free heap to ~5 kB
   for moments. Commands over the WebSocket (no new handshakes at all) would end it; later.
2. (Phase 7: done, §12f.) "Start" of a show is a command to every node (when it arrives), not a start on a common fleet time (§7).
3. (§12g: tested, works.) The RTC part of the black box was only seen with nothing pending at a reset (no reset while records waited);
   "no flash writes while armed" and pulse records need a firing board.
4. Alarm acknowledgements and the alarm history are per node (RAM); the black box keeps the history.
5. Another node's channels are shown as counts only (the fleet record has no per-channel data).
6. A relay must already run this build: the very first update to phase 5 could not be repaired through a relay.
7. An upload within 30 s after the node itself was updated is refused ("ota begin": the new image is not confirmed
   yet); try again after 30 s.

## 12d. Implementation notes (phase 6a: key catch-up, access rotation, heap churn, 2026-11-29)

What `mesh.cpp` (sections "phase 6a"), `identity.cpp`, `net.cpp`, `tlsdyn.cpp` and the page (`build/fleet_p6a/webui_fleet.html`)
decided; measured on the 4 C3 SuperMini of `nodes-31C9` (all FAULT). Reference: firmware README "Fleet phase 6a".

* **Access secrets come from a seed.** A removal (and `POST /api/rekey access=1`) rotates the fleet key **and** a new
  32-byte access seed (access version `aid`, + the UTC day of the browser's clock). WiFi password = 12 characters from
  `HKDF(seed, "ofw-ap-v1")`; TLS key = P-256 scalar `HKDF(seed, "ofw-tls-key-v1|n")`, serial from the seed, validity
  day − 2 … + 824 days, **deterministic ECDSA** (RFC 6979, on in the core's mbedtls): every node computes the identical
  certificate, nothing but the seed travels. The seed goes with the key in the per-member wrap (REKEY, help, catch-up,
  join bundle), never under a fleet key. NVS `facc` = {aid, day, seed, applied}; a newer record is applied at boot
  before the AP starts (317–348 ms). Measured: 4 nodes, same new fingerprint each time (75:7A… → EA:FE… → … → 05:3C…),
  old WiFi password refused on every node checked.
* **Coordinated restart** = all nodes reboot 5 s after the common key switch (13 s after the rotation is stored), never
  while this or any node is live (and the safety task waits while armed). A rotation is refused while a present member
  runs another build (the rotation frames changed with this build).
* **The page gets the new WiFi password** with a 128-bit claim it registers with the request (the request needs the
  admin password: a session token alone is not enough, a removed node can mint one until the switch); `POST
  /api/rotation claim=` (no session: sessions end with the key) answers with SSID, password, QR payload, time to the
  restart (2.5 s after the request in the test). "Also change the admin password" is asked for by the page **after**
  the restart, over the new certificate (before it, the removed node still has the WiFi password and the old TLS key).
* **Catch-up (missed ≥ 2 rotations).** Plain frames KEY_REQ 0x44 / KEY_RESP 0x45 (format frozen, `pver` 1), no fleet key
  needed: a node that sees ≥ 3 frames with a newer key version asks one sender (round robin, every 2 s, then 10 s),
  MAC'd with the pair key `HKDF(X25519(node keys), fleet id | numbers, "ofw-pair-v1")` (pinned keys); the answer carries
  secret + seed + entitlement, AES-GCM under `HKDF(pair key, request nonce)`. Removed numbers get nothing (counted).
  Responders rate-limit (per number 2 s, total 4/s, one X25519 per 500 ms, LRU pair-key cache).
* **Entitlement (found in the test).** A node just caught up still had the old roster and "helped" the removed node
  under the old key (refused only because it was 2 versions behind). Now every key carries an entitlement (NVS
  `fkent`: members at the rotation + `next_num`), help / catch-up only for entitled numbers, and a caught-up node drops
  its old key (RAM and NVS `ksold`).
* **Agreement (independent review).** A node that missed a removal still trusts the removed node (old roster, valid pair
  key). Answers are therefore adopted only when **two members agree** (hash of key + access + entitlement), or when only
  one member is heard for 8 s (a fleet of two); conflicting answers raise an ALARM and are never adopted. A rotation
  REKEY is only taken from the master this node follows, not while it catches up.
* **Heap churn.** Measured where the low happens (lowest free heap per activity in `/api/diag` `tls.heapLow`): not the
  handshake but the WebSocket pushes (TLS record + TCP send buffer + WiFi buffers of a 5 kB message ≈ length + 15 kB per
  client in a row) and big HTTP answers. Fixes: pushes in 1.4 kB WebSocket fragments, a per-client heap gate (a client
  that does not fit is "owed" and gets the latest state at the next 250 ms tick, round robin), lite pushes without the
  alarm history (full every 10 s / on change / for a new client), big HTTP answers chunked + 503 with Retry-After below a
  gate, TLS admission = learned handshake peak (13–20 kB, cap 26 kB) + 27 kB, handshake buffers 4 kB in / cert-sized out
  (2 kB), the own certificate + key of a session freed after its handshake (−1.07 kB per session), commands over the
  open WebSocket (`r <id> <method> <path>\n<body>`, never re-sent over HTTP), TLS session tickets (random key per node,
  new at each key rotation: never derived from the fleet secret).

**Measured (4 nodes, 2026-11-29):**
* Catch-up: #4 deaf + mute (`meshctl rxdrop=100 hello=0`) for 9 min while #6 was removed (key v5) and the key rotated
  again (v6): 0.38 s after it heard again it asked, 0.57 s later it had v6 + access v3 from #3, restarted 2 s later and
  was back as #4 on the new WiFi password and certificate. With a newer fleet build: #4 (build B2) deaf for 12 min while
  #1/#3 were updated (B3) and the key rotated twice (v7, v8): caught up by itself, then updated by the repair path
  (`X-Fleet-Target: 4` via #3, 37 s). The removed #6 (deaf at its removal) sent ≥ 41 key requests: all refused, it kept
  key v4 / access v1 and its AP the old password.
* After the review fixes (final build): #4 deaf during a key-only rotation; on its return it refused the REKEY (it
  followed itself as master, alone) and caught up by KEY_REQ: 3 answers, adopted on agreement, then took the next
  rotation normally. Not repeated with >= 2 missed rotations on the final build (the same path).
* Removal of a listening node (#7): it factory-reset itself (setup mode, no key); the fleet came up on access v6 (new
  fingerprint, old password refused); it was re-joined as #8.
* Heap churn (4 WebSocket clients + a poller with a full TLS handshake every 2 s, 2 × 60 s on a member): **min free
  heap 27.8 kB** (phase 5: 4.4–7.2 kB; same test today on the phase-5 build: 21.1 kB), pushes 0.98–1.05/s to all 4
  clients, no allocation failure; the poller got 27/30 and 3/30 answers (the rest refused at the TLS admission or 503:
  with 4 sessions open there is room for one more handshake only now and then).

**Open (phase 6a):**
1. No per-node signatures: a node that missed a removal can still be misled by the removed node when **no** other member
   answers it (only one member left besides it). Remove nodes while all others are present, or re-join an absent one.
2. Until the restart (13 s) the removed node holds the WiFi password and the old TLS key: an active man-in-the-middle in
   that window could read the new WiFi password from the page (not the mesh key, not the new TLS key, not the admin
   password: that is changed after the restart). Phones must forget the old certificate exception.
3. A fleet update reached no chunk on #1 once (one-hop data, weak link, §12b open point 5); the origin then committed
   anyway. (Phase 6b: reported per node and kept over the reboot, repair offered, §12e.) A pre-existing race made fleet updates fail at once ("timeout", 3 of 4 tries): fixed (signed time compare).
4. The push build waited up to 0.9–1.75 s for the mesh JSON lock in two runs (pushes late, not lost).
5. TLS session resumption is counted (`tls.resumed`) but untested with a real browser (the test client does not resume).
6. The page's new-password panel, QR code and WebSocket commands were checked in the mock preview only, not with a phone.

## 12e. Implementation notes (phase 6b: fleet channel, hotspot, fleet update result, 2026-11-29)

What `mesh.cpp` (section "phase 6b"), `wifiman.cpp` (new), `net.cpp`, `identity.cpp` and the page
(`firmware/openfireworks_node_v2/webui_src/webui_fleet.html`, generator `firmware/tools/gen_webui.py`, run by
`firmware/build.sh`) decided; measured on the 4 C3 SuperMini of `nodes-31C9` (all FAULT). Reference: firmware README
"Fleet phase 6b". The page source and its generator moved from `build/` into the repo (`webui_src/`, `firmware/tools/`).

* **WiFi mode AP+STA** on every node (the station interface scans; on the master it joins the hotspot). Scans go straight
  to the IDF (`esp_wifi_scan_start` + own `SCAN_DONE` handler): the Arduino scan class sets its "scanning" bit only after
  starting the scan, so a scan that ends at once loses its done event and the caller waits for the timeout (found: a
  fleet-wide restart booted after 60 s; with a 1 s timeout a 12-channel boot scan took 7 s, now 1.75 s).
  `WiFi.persistent(false)`: the WiFi driver never writes credentials to flash.
* **Channel record** (`T_CHAN` 0x0D, flood by the master every 2 s, every 0.3 s / 0.1 s while a switch or a cancel is
  pending): channel, record version, reason, pending switch (channel + fleet time), last evaluation (result, trigger,
  worst-case dBm of the old / best channel), the scan table (per node: mean incoming mesh delivery, per scanned channel
  number of foreign APs + summed power), hotspot state / channel / RSSI / address. Members take it only from the master
  they follow. Stored per node: NVS `fchan` (when it changes, through `safety_nvs_begin()`).
* **Evaluation.** Scan request `T_CHSCAN` 0x0E (flood) with a fleet time 0.7 s ahead: every node scans 1 / 6 / 11 and
  the channel in use (if it is none of them), active 100 ms per channel, 400 ms back on the fleet channel in between
  (the mesh and the AP keep running), and reports (`K_CHREP`, routed, MAC-acked). Power per channel = Σ over foreign APs
  (own fleet SSID excluded) of w × 10^(RSSI/10), w = 1 − |Δch|/5 for |Δch| ≤ 4; count = APs within ±2. The master takes
  the worst node per channel (−100 dBm = nothing heard), the best of 1 / 6 / 11 (ties ±2 dB: fewer APs), and switches
  only if the current channel is louder than −85 dBm and the best one is ≥ 6 dB quieter. No switch when a present node
  did not answer, runs another build, or an absent member's last known build differs (an old build cannot search), or
  the last fleet update left members out. Triggers: 30 s after becoming master ("fleet start"), 20 s after a join,
  median link delivery < 0.8 for 60 s (at most every 15 min), the UI button; the UI can also move the fleet to a channel.
* **Coordinated switch**: "channel c at fleet time now + 3 s". At T each node moves its AP (`esp_wifi_set_config`: the AP
  restarts on c; its stations are deauthenticated first so they look for the SSID again at once); ESP-NOW peers use
  channel 0 = the current one. **Never live:** the master announces only when nothing is live and cancels a pending
  switch when the fleet becomes live (record repeated for 1 s); every node also drops a pending switch at T if it or a
  node it hears is live; scans are stopped when the fleet becomes live; the hotspot station never scans or connects
  while live. A node without the fleet clock switches ~2 s after it got the record.
  Tried and rejected: `esp_wifi_set_channel` with stations connected (CSA, phones would keep the association): in AP+STA
  mode the AP then carried no data any more (association + WPA handshake ok, no DHCP, no ping; the IDF documents it as
  not allowed in AP+STA mode).
* **Finding the fleet.** Boot (power-on / crash; a planned restart — NVS marker `planned`, set by the safety task's
  reboot — skips it): stored channel 120 ms; no fleet AP there → channels 1–13 one at a time (90 ms each) → the channel
  with the most APs of the own fleet SSID. Running: the master of a part of the fleet (a node alone is its own master)
  with active members missing scans the other channels (80 ms each, 250 ms home in between) after 8 s alone / 20 s as a
  part, then after 30 s, 1, 2, 5 min, never live, not during a fleet update. The part whose present nodes include the
  lowest number of the two stays; the other one moves (its numbers come from the APs seen: roster chip id + 1 = AP MAC;
  fallback without a match: the bigger part). A node alone moves at once; a part moves by a coordinated switch.
  Unconfigured: setup AP + join beacons on the channel with the most `nodes-*` APs (boot, then every 10 s … 2 min while no
  fleet frame is heard and no phone is on its setup AP); the joined node stores the channel.
* **Hotspot** (`hs_ssid` / `hs_pass` of the replicated config; `POST /api/hotspot`, validated: SSID 1–32, password empty
  or 8–63 printable characters): only the master, 3 s after it became master. Scan for the SSID (all channels, 100 ms) →
  coordinated switch to its channel (never live) → connect on that channel + BSSID (Arduino auto-reconnect off: a lost
  hotspot must not make the station scan all channels) → DHCP → mDNS delegate `nodes.local` = the station address (the
  node's own `node-XXXX.local` answers on every interface; the DHCP host name is `node-XXXX`). Lost: retry after 5, 15,
  30, 60, 120 s; the fleet stays on that channel and keeps running. A new master tries the channel the old master used
  directly (no scan) first. If the hotspot moves its channel and takes the master's AP along (AP+STA follows the
  station), the master leaves it and puts its AP back; the next search plans a coordinated switch. Addresses in
  192.168.4.x are refused (the fleet AP's range). On the AP side `nodes.local` also resolves to the hotspot address
  (one mDNS record for all interfaces); phones on the fleet AP use 192.168.4.1.
* **Fleet update result (§12d open point 3).** The origin now expects every present member and lists absent active
  members as "not present at the start"; when no member is ready nothing switches (also not the origin). Every member
  that is not READY is reported with its reason; the record (NVS `fotalast`, written before the common reboot: RTC memory
  does not survive a reboot into another build — its layout moves; a record of another layout is ignored once) also
  lists the ready members, and after the reboot a ready member that still runs the old build counts as "ready, but missed
  the switch" (the COMMIT is not acknowledged). The origin raises "update incomplete" per node until it runs the new
  build; Settings shows these nodes with "Update this node" (also when absent). No scan (channel evaluation, search,
  hotspot) runs while this node sends or receives a fleet update or waits for its COMMIT.

**Measured (4 nodes, 2026-11-29):**
* Evaluation at fleet start: channel 1 had a foreign AP at −22 / −35 dBm at the two nodes next to the PC → fleet moved
  1 → 6 (worst −100 dBm). Later evaluations stayed ("current channel is the best / quiet").
* Coordinated switch, 4 nodes: every node switched 0.23–0.94 ms after the fleet time, the nodes of one switch within
  0.12 ms of each other (e.g. 807 / 817 / 893 / 929 µs); no node went missing, no master change. Final build (stations
  deauthenticated first): 0.54–2.8 ms (the node with the Pi on its AP was the latest). The Pi (NetworkManager,
  BSSID pinned, autoconnect) was back on the AP 21.6 s after the switch with the plain AP restart, 15.9 s with the
  deauthentication first (NetworkManager notices late and rescans; phones were not available for the test).
* Node deaf during the switch (`meshdrop 100` on #3): missing 2.9 s after the switch, found the fleet by one search scan
  (3 fleet APs on channel 6), present again 12.8 s after the switch.
* Returning node (#8 deaf, fleet moved 11 → 6, #8 rebooted): boot scan 125 ms (stored channel, no fleet AP) + 1.75 s
  (other channels) → channel 6, network up 1.9 s, all members present 2.2 s after the boot (before the scan fix: 7 s).
* Join on another channel: #8 removed (factory reset) → its setup AP came up on channel 6 (the fleet's), followed the
  fleet when it moved to 11 (master's fleet-start evaluation after the restart), joined there as #9.
* Hotspot (the Pi's wlan0 as NetworkManager AP + DHCP, WPA2): fleet on 6, hotspot on 11 → fleet switched 6 → 11 ~5 s
  after the hotspot appeared, master connected (that run included a master handover); second run (fleet on 11, hotspot
  on 1): master scan 5.9 s → switch 3.0 s → connected 1.3 s after the switch. `nodes.local` and `node-XXXX.local` resolved
  on the Pi (avahi); the UI and API worked over the hotspot (`https://nodes.local/`).
* Master change on the hotspot (USB reboot of the master): the new master reachable on the hotspot 15.4 s after the old
  one went silent (with a scan), 9.8 s with the direct reconnect; `nodes.local` followed to the new address.
* Hotspot switched off: the master state "not found / lost", alarm "hotspot lost" after 30 s, all 4 nodes present.
* STOP (5–6 STOPs each, handled on the members, vs the origin's fleet time): without the station 2.7–4.2 ms; master on the
  hotspot 2.6–3.4 ms (one STOP 8–9 ms on all nodes: origin side); hotspot lost (master retrying scans) 2.6–3.9 ms (one
  5.5–6.4 ms). Phase 4: 2.5–3.8 ms. Clock residual: −6 … +60 µs without, −22 … +28 µs with the station.
* Free heap on the master with the station + an HTTPS session: 55.2 kB, lowest since boot 38.2 kB (target ≥ 25 kB).
* Fleet update result: with #4 deaf to the origin (`meshdrop 100` from #3): "2 of 3 member(s) ready (3 rounds); NOT
  updated: #4 (no answer)", the others switched; repaired with "Update via #1" (relay) in 37 s + the relay's pass. A
  natural failure on channel 6 from #3 (a power-supply node): "1 of 3 member(s) ready; NOT updated: #8 (incomplete), #4 (no
  answer)". Fleet update duration varies with the origin: from #1 36–37 s, from #3 97–112 s (3–10 rounds).

**Open (phase 6b):**
1. Phones were not tested (reconnect after a switch, `nodes.local` on Android / iOS, a real phone hotspot); the Pi
   stood in for both.
2. The channel metric counts WiFi networks only; it does not see non-WiFi interference, and the mesh delivery of other
   channels is unknown until the fleet is there. A switch back when the mesh got worse on the new channel is not
   implemented (the link-drop trigger re-evaluates by the same metric, at most every 15 min).
3. Two parts that each see none of the other's lower numbers stay apart until visibility changes (or a restart: the
   boot scan joins the bigger group). A master on a hotspot cannot move to merge with another part.
4. The fleet update result lives on the origin only (a page on another node sees the build mismatch of present nodes,
   not the absent ones). A changed `FotaLast` layout between the running and the new build drops the record once.
5. While the fleet is live, a lost hotspot is not searched for (by design); the master's station stays down until the
   show ends.
6. The repeated search of a part with permanently missing members costs ~1 s of off-channel time every 5 min.

## 12f. Implementation notes (phase 7: status LED scheme, fleet-synchronous show start, 2026-11-29)

What `ledpat.h` (new), `leds.cpp`, `safety.cpp`, `mesh.cpp` (section "phase 7"), `firmware/tools/gen_webui.py` and the page
decided; measured on the 4 C3 SuperMini of `nodes-31C9` (all FAULT, no firing board, no WS2812 on them). Reference: firmware
README "LED colour code" and "Fleet phase 7". QUEUE item 4 (owner-approved scheme) is implemented as specified.

**Status LEDs (head 0 = safety, head 1 = fleet / radio).**
* **One decision, two renderers.** `led_codes()` (pure, `ledpat.h`) turns the node state into codes: head 0 pattern, head 1
  pattern, overlay flags (sync flash, master flash, client double flash, identify). The safety task calls it for its LEDs and
  publishes the same codes; STATUS / FLEET carry them (`led` in `/api/fleet`); the page renders them with the pattern and
  flash tables that `gen_webui.py` copies from `ledpat.h` into the page (`@@LEDPAT@@`). A host check
  (`build/fleet_p7/ledtest/cmp_mirror.sh`: the C functions vs the page's JavaScript twin, every pattern × 16 overlay
  combinations × 3 numbers × 10 ms steps for 12 s = 979 200 samples) is byte-identical. The mirror animates in the browser
  on the node-reported fleet time (`fleetMs` + age), so its flashes are in step with the real LEDs up to the network delay.
* **Inputs.** Safety part from the safety task (state, arm request, busy, self-test, battery too low to arm = resting VSYS
  present and < 4.6 V, factory-reset countdown); fleet part from the mesh task every 250 ms as one atomic word (setup /
  fleet, alone = active members exist but none present, master, weak = path to the master quality < 0.6 or first hop RSSI
  < -85 dBm (the alarm limits), firmware update + progress, synced, client = AP station or web session, number). The safety
  task never waits for the mesh (lock-free word; the fleet time read is a short critical section).
* **Rhythms** (colour-blind / bright light): steady (safe, member, master), 1 Hz (battery low, weak link), 2 Hz (armed,
  fault), 4 Hz (alone), 8 Hz (arm request), ramp (update), slow 3 s pulse (setup), long/short (number). On the 2 s fleet grid:
  white flash at 0 (every synced node at the same instant), master +250 ms, cyan double flash +500 / +700 ms (client).
  Precedence head 1: factory reset > firmware update > number blink > setup > alone > master > weak > member.
* **Timing.** Heads evaluated every 10 ms, aligned to the fleet 10 ms grid (synced nodes change at the same fleet instants);
  a WS2812 frame only when a colour changed or every 200 ms (was: every 200 ms), never in the 5 ms before a due cue (the fire
  path refuses while a frame is on the wire). The 0.28 A cap is unchanged (`build_tx`).
* **Identify** (`identify` command: UI tile / sheet button, any node, routed through the master like every remote command;
  the target handles it in the mesh task, not the safety queue): 10 s, 250 ms on / off, all 24 channel LEDs + head 1 white,
  head 0 alternating white with its safety pattern (never while ARMED / arm request); while live only head 1. Module LED: 10 Hz
  flicker.
* **Update progress bar** on the channel LEDs only when no channel has a plug (MATCH / OPEN / SHORT), never armed / arming /
  live; web upload (bytes) or fleet update (chunks received; origin: chunks sent).
* **Power-up number** on head 1 once per boot after the number is known (500 ms dark, tens × 700 ms on / 300 off, 400 ms
  dark, ones × 150 on / 350 off); USB `lednum` repeats it.
* **Mixed builds.** STATUS / FLEET grew (LED codes + show result); the receivers check exact sizes, so a node on another build
  is simply absent from the fleet record (and cannot verify session tokens: no FLEET record = no session clock) until the
  fleet update brings everyone to one build. Single-node web updates across this change therefore need the fleet update path.

**Fleet-synchronous show start (§7, phase 5 open point 2).**
* The fleet page's Start sends `seq start` to all nodes; the **master** rewrites a fleet-wide `seq start` into
  `seq start @T` with T = its fleet time + 1.5 s (the dispatch retries 4 × 300 ms inside that). Each node posts it to its
  safety task like every remote command (session, CSRF, freshness, "critical command older than 2 s = dropped" unchanged).
* The safety task accepts it only if armed (the existing rules: BOOT confirmation etc. happened at arming), not running, a
  list is loaded, **synced** to the fleet clock, T is 20 ms … 10 s ahead and the arm time left covers the list + the wait.
  Otherwise "show start refused: …" (result to the UI) and the node's show state is "not started".
* The list then runs on the **fleet clock**: cue due = T + t_cue in fleet time (not a local deadline: the crystals differ by
  13–31 ppm = up to 1.9 ms per minute). A node that is no longer armed at T does not start
  ("show NOT started", state "not started"); one that lost the fleet sync starts anyway on its last offset and records
  an ANOMALY (owner, 2026-12-08). STOP stays immediate: flag first, the waiting list ends at once on every node.
* **Exactness.** The safety loop runs every 1–2 ms; a cue due within 3 ms is waited for in the task (busy, on the fleet clock,
  bounded to 3.5 ms, ends at a STOP). Found in the test: a wait on a local deadline ended 0–6 µs before the fleet-clock due
  time, so the cue went to the next loop pass (0.1–1 ms late, ~10 % of cues); the wait now runs on the fleet clock itself.
  Lower tasks (mesh, WiFi, web) wait during these ≤ 3.5 ms; a STOP arriving meanwhile is handled after it. (§12g: the wait
  now sleeps until 250 µs before the cue; STOP pre-empts it.)
* **Reported** per node in the fleet record (`show`: scheduled / running / done / not started / stopped, lateness of the
  first cue vs T, largest |lateness|); the Show page lists it; every cue is a black-box event with its fleet time (µs);
  USB `seq log` lists the last 16 (fleet time, lateness, loop gap before it).
* **Bench simulation** (bench build only, `bench simarm <s>`, also as a fleet command): a list may be started without arming
  (also in FAULT); the cues run with their exact timing and are only logged (`SIM cue …`), nothing is driven (no barrier,
  chain, RMT or LED). It counts as armed for NVS writes (refused) and ends at the end of the list, STOP, disarm, or after
  ≤ 600 s; it can never coexist with a real arming (refused while arming / armed / waiting for BOOT). The show build has no
  such path: on boards without the firing PCB (FAULT) every start is refused.
* Temperature sensor reads (~0.45 ms in the safety task) no longer run while a list runs (they already did not while armed).
* The build hash now includes the variant (bench / show of the same sources are different builds in the fleet).

**Measured (4 nodes, 2026-11-29; bench build for the show start, show build for the rest).**
* **Show start**, final code (25 + 15 starts, 4 nodes, 5 cues each at 0 / 0.25 / 1 / 2.5 / 4 s, 700 cues): every cue
  **0–9 µs** after its due time T + t_cue on the node's fleet clock (median 1–2 µs). The start reached the nodes
  1483–1499 ms before T. Fleet clocks against each other: the same HELLO received by #1 (master) and #9 gave
  −126 … +233 µs (median +41 … +103 µs, 3 samples of ~21 events); member residuals at the run ends −36 … +97 µs. So all
  four nodes execute within ~0.25 ms of each other and of T (target 1 ms). Before the fleet-clock wait fix (b10, 20 starts):
  ~10 % of cues 0.1–1.05 ms late (diagnosed with the loop gap + "previous due" record: the local-deadline wait ended 0–6 µs
  early); with a 2 ms window and the old wait: up to 1.04 ms.
* **Edge cases**: #4 not (simulated-)armed: "web seq refused: FAULT latched", state "not started", the others "done"
  (0–3 µs). STOP 0.5 s after the start command (before T): all four "stopped", no cue. STOP 2 s after (during the list):
  cues 1–3 ran, all "stopped" before cue 4. A node without a list: "no cue list" (not an error). Show build on the
  FAULT boards: the fleet Start answers "web seq refused: FAULT latched" on all four; `bench simarm` is "command not allowed".
* **LEDs** (`ledmon`, no WS2812 fitted on the test boards; the RMT drives GPIO10 regardless):
  member = green steady + 60 ms white flash at fleet x.000 every 2 s (logged at .000–.006, first build without the 10 ms
  grid alignment; then on the grid); master = blue + flashes at 0 / 250 ms; head 0 FAULT magenta 250/250 ms. `lednum` on #9:
  9 blinks of 140–150 ms every 500 ms. Remote identify #1 → #9: from 127.750 to 137.760 s (10.0 s), head 1 white 250/250,
  head 0 white alternating with magenta; while a (simulated) list ran: only head 1 blinked (channels and head 0 unchanged).
  `meshdrop 50` on #9: "weak link" (yellow 1 Hz) after 4.8 s, back to member 2 s after the drop ended; `meshdrop 100`:
  "alone" (red 4 Hz) after 3.0 s (0.5 s of "master of itself" blue before the others were marked missing). Fleet update
  received by #9: purple ramp on head 1, the channel bar grew 0 → 24 purple LEDs over the 34 s receive, back to normal at
  the commit. Client: the Pi on #1's AP → #1 reports `f = 5` (sync + client); identify of #3 → `f = 11` in `/api/fleet`.
  Mirror: page twin = C for 1 958 400 samples (all patterns × 32 overlay flag combinations); the mock preview animates the
  tiles (green / blue / yellow blink / number / cyan flashes seen in the DOM).

**Independent review (2026-11-29), fixed:** a list started under the bench simulation could become a real show if an arm
request was pending and BOOT was pressed (the sim flag was evaluated per cue) → the sim is latched per list (a sim list never
fires and ends when the node is armed), arming is refused while a list runs or the sim is set, and a sim start is refused
while arming / waiting for BOOT; `mesh_fleet_us` returned no value without the mesh (a running list would have stalled) →
always a value; two busy waits in one pass (start + first cue) could hold the lower tasks ~7 ms → one budget per pass
(≤ 3.5 ms); the status frame right after a pulse ignored the hold before the next cue → the next supervisor pass draws it;
identify flashed head 0 while live (design: only head 1) → separate flag `LF_IDENT_ALL`; T unbounded (`strtoll` saturation,
signed overflow) → T ≤ 2^40 ms, digits only; a 64-bit sim deadline read from another task → 32-bit copy; a refused start
kept the lateness of the previous one, a node without cues showed "not started" in red → reset / own state "no cue list";
LED frames written by tests (battery check) were not seen by the change detection → it compares with the last frame
sent by anyone.

**Open (phase 7):**
1. Nothing was seen on real WS2812 LEDs (no board with them yet): colours, brightness, the current cap with the new
   patterns, and the GPIO10 waveform were checked only as computed values (`ledmon`) and RMT calls. No logic analyser was
   connected for a WS2812 frame capture.
2. Setup-mode pulse and the 2-digit number blink were not seen on a node (no factory reset done; no node ≥ #10); both
   are covered by the host comparison of the pure functions.
3. Real firing: the start path with real arming (BOOT confirmation, `do_fire` timing incl. the 20 ms pulse gap, LED hold before
   a cue) needs the firing board. The bench simulation runs the same scheduling code but drives nothing.
4. (§12g: done.) The busy wait before a cue (≤ 3.5 ms per cue) delays the mesh / WiFi / web tasks meanwhile; a STOP arriving then is
   handled after it (≤ 3.5 ms more). Dense shows (many cues per second on one node) cost up to ~0.35 % CPU per cue/s.
5. The mirror's phase follows the fleet time the page last received (network delay) and starts a number blink when it
   first sees it; on an unsynced node the LEDs use the local clock, the mirror the fleet time (colours and rhythm agree,
   phases may not).
6. Lateness in the fleet record is clamped to ±32.767 ms (the node's own black box keeps the exact value).

## 12g. Hardening (STOP during the cue wait, black box recovery, soak, review fixes, 2026-11-29)

What `safety.cpp`, `mesh.cpp`, `net.cpp`, `tlsdyn.cpp` and `bb.cpp` changed; measured on the 4 C3 SuperMini of `nodes-31C9` (all
FAULT, no firing board; bench build for the timing tests and the soak, show build at the end). Reference: firmware README
"Fleet hardening". Tools and raw data: `build/fleet_hard/`.

**STOP during the cue wait (§12f open point 4).**
* The safety task (priority 24, above the WiFi task) waited for a cue due within 3 ms busy, up to 3.5 ms: the WiFi, mesh and
  web tasks could not run, so a STOP arriving then was not even received before the wait ended, and a dense list starved the
  WiFi task (STOP frames came late or only by a later rebroadcast).
* Now the wait blocks on a task notification until 250 µs before the due time (one-shot GPTimer, interrupt priority 3, ISR
  gives the notification) and only that last part is busy on the fleet clock. `safety_stop()` notifies the task when it is in
  the wait (it skips the cue and returns at once). A failed timer init keeps the old busy wait. The ≥ 20 ms pulse gap in
  `do_fire` is slept the same way (review finding), and a STOP raised during the gap or the chain steps refuses the pulse.
* After the flood went out, `safety_stop_kick()` wakes the safety task out of its 1-tick queue wait (it handles the STOP
  now, not at its next pass); not before the flood: a disarm waits for the rail (up to ~20 ms) and would delay the relay.
  A received STOP frame goes to the front of the mesh receive queue (review finding).
* Measured (bench simulation, 128 cues 6 ms apart on every node = the nodes in a cue wait ~40 % of the time; web STOP
  through #1 at a random moment inside the list, kept-open HTTPS connection; STOP handled on the 3 other nodes vs the
  origin's fleet time): **before** 48 values (one of 16 STOPs came after the list end) median 5.8 ms, 90 % 10.0 ms, max 10.8 ms; **after** (final code) 42 values
  median 4.0 ms, 90 % 7.0 ms, max 7.5 ms; idle reference (no list) median 3.6 ms, max 5.0 ms. Cue timing unchanged: 12
  fleet starts × 4 nodes × 5 cues **0–6 µs** late; timer wake at most 21–33 µs after the planned instant (margin 250 µs),
  busy part ≤ 233 µs, no cue late because of a wake.

**Black box RTC recovery (§12c open point 3).** Tested on #9: a cue list loaded (fleet live → no flush anywhere), events made,
70 s waited; 12 records waited in RTC memory (684 bytes); USB `reboot` (RTC watchdog system reset, reason 7); after the boot
all 12 records were in flash with their seq, content and order unchanged, the boot record says `recovered: 12`, and the
next record continued the seq (no gap, no duplicate). Fixed on the way: records that reached the flash before the reset
(written, tail not yet moved) were written twice after it (now dropped by seq at boot); the ring walks stopped at 200
records (the 4 kB ring can hold up to 256).
* Found: the 4 kB RTC ring overflows while live with very dense lists (the 128-cue bench lists dropped 3452 records on #9:
  every SIM cue is a ~80-byte event). A real show writes ~116 bytes per cue (pulse record + cue event): ~35 cues per node
  fit, one node has 24 channels. Records dropped are counted (`dropped`, boot record).

**Independent review (2026-11-29, fresh agent, the complete firmware diff + this document), fixed:**
1. (high) A request over a WebSocket was authorised by the socket number only and the client table was never cleared at a
   close (only by the push loop, which skips below 41 kB free heap): a new connection that got a reused socket number could
   send `r …` requests (fire, arm) with the previous client's session. Now the server's `close_fn` clears the socket's
   WebSocket, ticket-pending and activity entries, and a request must come from the TLS session that showed the ticket.
2. (medium) The origin of a fleet update held no flash lock while sending (30+ s): it could be armed and would then write
   the boot partition while armed; members verifying the image (1–3 s in the mesh task) relay no STOP. Now a fleet update is
   refused while the fleet is live (at the upload and when it starts), the origin aborts if the fleet becomes live, and
   arming is refused while this node sends or receives one. Tested: upload with a cue list loaded on #3 → "fleet update not
   started: the fleet is live".
3. (medium-low) The 20 ms pulse gap was busy at the highest priority without a STOP check: a STOP waited behind it and one
   more cue fired → slept, STOP refuses the pulse (above). Not testable without the firing board.
4. (low) After a reboot of the receiver the replay window of a sender is empty: frames recorded in the sender's current boot
   (CTL, CHAN, FLEET) are accepted once more → not fixed (DoS of a node that just booted, not armed; same as §12 open
   point 3). Commands, BOOT presses and handovers carry freshness and are safe.
5. (low) STOP frames waited in the receive FIFO behind other frames → STOP to the front (above).

**TLS admission (found in the soak).** The admission (free heap ≥ handshake peak + 27 kB) learned the peak as the largest since
boot; one outlier (another task allocating during a handshake) set it to the 26 kB cap for good → 53 kB needed, while a node
has only ~50 kB free with one session (phase 5: 61 kB; static RAM grew by 5 kB since phase 5, AP+STA since 6b). On the node
with the Pi clients, 3 WebSocket clients + a poller with a new TLS connection every 2 s got 4–10 % of their connections.
Now the peak is the largest of the last 8 handshakes (≥ 18 kB): an outlier ages out. On the busiest node handshakes of
26–28 kB still recur under that load, so it stays near the cap there.

**Soak (bench build 6f773a00d46d, 2 h 5 min of cycles, 10:49 … 13:03 incl. diagnostics; `build/fleet_hard/soak_1129_1049/`).** All 4 nodes;
the Pi on #1's AP ran 2 WebSocket clients (reconnect after 6 s without a push, like a strict page) + 1 poller (`/api/fleet`
every 5 s, a new TLS connection each time); every 4 min a fleet-synchronous bench start (5 cues per node, 0 … 4 s), in 40 % of
the cycles a web STOP during the list, in 20 % an extra idle STOP; two forced master losses (master deaf + mute 20 s:
`meshctl -1 -1 0 20` + `meshdrop 100 ffffffff 20`), two receive-only drops of the master (scripted), one channel
re-evaluation.
* **Resets: 0** (uptime grew by 7790–7910 s on every node over the soak, no boot in between). **Heap min since boot:** #1
  (the web clients) 16.4 kB, #3 38.5 kB, #4 37.5 kB, #9 37.1 kB; no allocation failure on the mesh / safety side.
* **Fleet starts:** 24 read back: 11 done, 11 stopped by the STOP (all nodes alike), 2 not started (the `simarm` request of
  that cycle was refused by the TLS admission, so the start was correctly refused: "FAULT latched"); **every cue ≤ 3 µs**
  late; cue waits slept 51 times per node, timer wake ≤ 27 µs late, busy part ≤ 193 µs.
* **STOP** (10 read back): members 2.5–6.7 ms after the origin raised it (median 3.3 ms), the origin itself 0.1–0.85 ms.
* **Clock residuals** (24 fleet records): −30 … +50 µs; right after a master change up to +326 µs for a few seconds.
* **Master losses:** deaf + mute master → new master after ≤ 4 s (#9 → #1 epoch 2, #1 → #9 epoch 3), the old master back as a
  member 31 s later (after the 20 s revert); "node missing", "no master", "master changed", short "clock not synced" and
  weak-link alarms, then clear. A master that only stops receiving (still sends HELLOs) stays master (by design: liveness =
  its HELLOs; it sees the others missing for 20 s). 3 remote commands in those windows answered "no answer within 30 s".
* **Channel re-evaluation:** all 4 nodes scanned 1 / 6 / 11, result "stay: the current channel is the best" (channel 11,
  worst-case −100 dBm), no switch.
* **Alarms:** 58 alarm ids raised (mostly the master-loss windows: node missing, weak link, clock, master changed; FAULT ×4 per
  boot; one "#1 clock off by 207 ms" right after the boot before the soak).
* **Black box:** 400–500 new records per node, no flash error, no drop during the soak (the earlier drops came from the
  128-cue bench lists).
* **Web (the weak part):** pushes 0.22–0.23 /s per client (target 1 /s), ~1000 reconnects per client in 2 h, the poller got
  34 % (500 of 1456) of its requests: the node with the clients sits at ~45 kB free, below the admission and the push gates,
  so new TLS connections are refused and pushes held back; every refused client makes a new handshake. A gentle load on the
  final show build (2 WebSocket clients that keep their socket, no poller, 90 s on #1): 82–84 pushes each (0.92 /s), no error.
  So 1–2 phones work; 3 clients or clients that reconnect and poll with new TLS connections do not.

**Final state:** all 4 nodes on the show build e9e6c3c27681 (fleet update after a single-node update of #9), one fleet, master
#3, all synced (residual 0 … 10 µs), black box RTC recovery repeated on the show build (12 records, order intact).

**Open (hardening):**
1. (§12h: done, 4 live clients per node.) Web capacity: ~50 kB free with one session; see above. Needs RAM back (static buffers, WiFi buffers of the station
   interface when no hotspot is set) or smaller admission / push reserves after a measurement of what the mesh and the
   safety task really need.
2. (§12h: fixed.) The "master changed" alarm is shown with "#0" while a new master is being elected (text of the previous change with the
   current master 0); cosmetic, gives the alarm a new id (one more beep).
3. The pulse-gap sleep, the STOP check before the RMT start and the arming refusal during a fleet update need the firing
   board to be tested; the WebSocket socket-reuse fix was not exercised by an attack test (normal use tested).
4. Replay after a receiver reboot (review finding 4) stays open (DoS only).

## 12h. Web capacity (4 live clients per node, RAM recovered, push deltas, 2026-11-29)

What `net.cpp`, `wsdelta.cpp` (new), `olog.cpp`, `mesh.cpp`, the sketch, `firmware/build.sh` and the page changed; measured on
the 4 C3 SuperMini of `nodes-31C9` (all FAULT, no firing board). Reference: firmware README "Fleet web capacity". Tools and raw
data: `build/fleet_web/` (see its `devices.txt`). Owner requirement: PC, tablet and phones at the same time, status at least
once per second (§12g open point 1: ~50 kB free with one session, 0.22 pushes/s per client in the soak).

**Where the RAM went (measured, show build e9e6c3c27681 before this work).** Static RAM 101.5 kB (Arduino "global variables";
the map file per module: `mesh` 25.4 kB, `olog` 12.3 kB, `safety` 10.5 kB, `net` 9.0 kB, WiFi driver ~10 kB, rest small).
Free heap at the boot milestones (`/api/diag` `bootHeap`): 184.6 kB at `setup()`; safety task −9.9 kB; `WiFi.mode(AP+STA)`
(driver, buffers, netifs, lwIP / WiFi / event tasks) −59.9 kB; TLS key −1.4 kB; HTTPS server (10 kB task) −16.2 kB; mDNS −9.4 kB;
mesh (8 kB task, 20-frame receive queue, ESP-NOW) −17.0 kB → 69.9 kB; at run time ~12 kB more (timers, sessions, mesh state);
52.3 kB with one HTTPS session. Task stacks (bytes never used since boot, after handshakes, pushes, a full signed upload):
loop / console 4.9 of 8 kB, network events 3.5 of 4 kB, HTTPS 5.9 of 10 kB, mesh 3.5 of 8 kB (3.45 kB lowest in all phase-6/7
diagnostics), safety 5.7 of 8 kB, esp_timer 7.8 of 8 kB, WiFi 4.8 kB, tcpip 3.8 kB, mDNS 2.9 kB (the last four are fixed in the
precompiled IDF). One idle WebSocket client costs ~4.3 kB (TLS context + session + socket); a push of the 6 kB fleet record
took up to 15 kB for moments (TLS record, TCP send buffer until the ACK, WiFi TX copy) for every client in a row.

**Recovered.**
* Static −13.9 kB (101.5 → 87.6 kB): the console log ring 12 → 5 kB (the console's own JSON dumps — `mesh`, `fleet`, `cmdres` —
  go straight to USB from the console task; the largest burst through the ring is the event list, up to ~3.5 kB); the `/api/status`
  snapshot (device + 24 channels + events, 5.1 kB) on the heap for the request only (25 events, as it sent); the certificate
  generation buffers (1.7 kB, setup mode) on the heap.
* Stacks −4 kB: loop / console task 8 → 7 kB (`SET_LOOP_TASK_STACK_SIZE`; 3.3 kB used in normal boots, ~5 kB when `setup()`
  generates or derives the TLS certificate: bench `tlstest`, 2.2 kB left), network event task 4 → 3 kB (build flag; 0.6 kB
  used), HTTPS server task 10 → 8 kB (4.4 kB used at most). The mesh task keeps 8 kB (4.7 kB used in phases 6–7) and the safety
  task 8 kB (generous).
* Mesh receive queue 20 → 12 frames (−2.2 kB; at most 4 waiting in fleet updates and dense STOP tests before, 6 with STOP
  frames counted too in the final runs; counter `rxQueueMax`, no drop).
* Result: free heap at the end of the boot 69.9 → 91–93 kB; with one HTTPS session ~71–75 kB (was 52 kB; phase 5: 61 kB).

**Pushes: one record per tick, sent as a delta.** The fleet record (~6 kB) is still built once per tick for all clients; it is
now sent as a **delta** (`wsdelta.cpp`): the node keeps the 32-bit hash of every leaf value of the last record and the shape of
every root member (keys, nesting, ids of keyed arrays = arrays of objects whose first key is `num` / `id`). A new record goes
out as `{"t":"d","seq":n,"base":n-1,"ms":…, …changes…}`: changed leaves at their place, objects with changes nested, keyed
arrays as `{"@":[{"num":3,…changes…}]}`, a root member whose shape changed whole as `{"~":value}`; only a change of the root's
own keys (or no base, no memory, a delta larger than 4 kB) sends the full record. Leaves under `alarmLog` (their ages change every second) are compared
every 10 s only. The page merges (`dApply`: values replace, objects merge, `@` merges by the first key, `~` replaces) and asks
with a `f` frame for the full record when a delta does not fit its state (seq). Full records carry `seq`; a client that got
record n−1 gets the delta of n, one that missed one record gets the two last deltas, everyone else (new, out of sequence,
asked, every 30 min) the full record. The node knows which record each client got (TCP keeps the order; a send that failed
closes the socket). Delta of the 4-node fleet in the 30-min runs: 0.70–0.79 kB on average per second (links, clock residuals,
ages), max 2.8 kB.
Tested on the host with the same source (`build/fleet_web/deltatest/`: 4 × 1500 random record sequences incl. nodes, alarms,
optional keys and root keys coming and going, escapes, too-small output buffers) and the page's own merge function: every
merged state equal to the record (alarm history at every 10-s point).
* The per-client heap gate is now `2 × message + 10 kB + 25 kB reserve` for a delta and `2.5 × message + 6 kB + 25 kB` for the
  full record (was message + 15 kB + 25 kB; measured depth of a send with 4 clients, a 5th retrying and reconnects: full
  6.7 kB → up to 18.9 kB, delta ≤ 2.8 kB → up to 15 kB, other tasks' allocations meanwhile included; diag `depthFull` /
  `depthDelta`); in a round the clients that need the full record go first, and when
  nobody needs it the record (6 kB) is freed before the deltas go out. A client that does not fit is skipped for this tick,
  the next one may still get its (smaller) delta. Big HTTP answers got the same measured margin: `/api/fleet` and
  `/api/diag` need 52 kB free (was 48), `/api/status` 54 kB (a 7 kB answer went 24 kB deep; else 503 + `Retry-After`). A build needs the reserve + the record + the
  larger of the mesh snapshot (~5 kB) and the delta work (4 kB buffer + old and new leaf hashes); the stored deltas live until
  the next record (~1–2 kB).

**4 live clients, a 5th gets "busy, retry".** At most 4 WebSocket clients per node (was 6). `GET /api/wsticket` answers 503
`{"error":"busy, retry","busy":1,"retryS":5}` (+ `Retry-After: 5`) when all 4 slots are taken, and a ticket frame that finds
no free slot (race) gets `{"t":"busy","retryS":5}` before the close. The page shows "This node already serves 4 live screens:
retrying …" and tries again after 5–6 s **without polling meanwhile** (a polling 5th client would take the heap the four
need); when a client leaves it gets in at its next try. The 4 clients per node add up over the fleet (each node serves its own
AP's clients). A client that sends no frame for 20 s loses its slot (the page sends `p` at least every 5 s, also from its
message handler: timers of a hidden tab are throttled, messages are not). All review-fixed rules stay: ticket bound to the session, requests over the socket only from the TLS session
that showed the ticket, token checked before every push, entries cleared at the socket close; a `f` request marks the client
for the full record at the next due tick and forces a build at most every 2 s per client.

**Polling and request connections (found in the 30-min runs).** A page whose socket waited for its first (full) record polled
`/api/fleet` every second (stale after 2.5 s); each poll kept a request connection — a TLS session of its own — open, and with
4 clients the node then lacked the heap for exactly that full record (two clients got nothing for a minute). Now the page polls
only without a socket or when an open one stays silent for 8 s, a polled record is only taken while the live link does not
deliver (8 s), and the node closes the request connection right after the ticket answer (the page opens the WebSocket next;
its commands go over it), so that session is not held for the 5 s idle time during the WebSocket's handshake.

**"master changed" during an election (§12g open point 2).** The alarm is no longer raised while the master is 0 (it read
"#0" and got an id of its own, one beep more); "no master" covers that time, the previous "master changed" ages out normally.

**Also.** `/api/diag` lists every task's stack high-water mark (`tasks`), the boot milestones (`bootHeap`), `heapTotal`,
and per push kind (`pushFull`, `delta`, `deltaBytes`, `deltaLenMax`, `twoDeltas`, `shapeChanges`, `replaced`, `askedFull`,
`busy`, `silentDropped`, `buildGapMaxMs`, `depthFull` / `depthDelta` = deepest send of each kind); `mesh.rxQueueMax`. Bench
build: USB `tlstest` (stack depth of the certificate generation / derivation in the console task). The bring-up build compiled again (the cue wake timer was called outside its
`#if OFW_ARMING`; 0 warnings in all three builds).

**Measured (4 nodes, 2026-11-29; 30-min runs; clients = one Python process per browser on the Pi, like the page: own login,
ticket, WebSocket kept while open, `p` every 5 s, deltas merged with the page's merge rules, reconnect 3 s after a drop, polling
only without a socket, TLS sessions resumed like a browser; the Pi's two WiFi interfaces on two node APs).**

| | before (show e9e6c3c27681, §12g) | after (bench 1b3075c5420a run C / show c34d899a0cb5 run D) |
|---|---|---|
| static RAM | 101.5 kB | 87.6 kB (`net` 9.0 → 2.2 kB, `olog` 12.3 → 5.2 kB) |
| free heap at the end of the boot | 69.9 kB | 91–93 kB |
| free heap with one HTTPS session | 49–52 kB | 69–75 kB |
| free heap at push time with 1 / 2 / 3 / 4 clients | – | 71.5 / 67.5 / 63.0 / 58.8 kB (~4.3 kB per client) |
| push per client per second | 4.9–6 kB (full record) | delta 0.70–0.79 kB (max 2.8 kB); full record 5.8–6.7 kB only for a new client |
| 4 clients on one node | soak: 2 clients 0.22 pushes/s, ~1000 reconnects each; 2 that keep their socket 0.92/s | run C: 4 on #9 (+ a 5th retrying) 0.999–1.000 pushes/s each (20 / 30 min), no reconnect, 1 full record each, longest gap 2.4 s; run D (final show build): the same, 0.998–0.999 pushes/s each, no reconnect, longest gap ≤ 2.5 s |
| clients on 2 nodes at once | – | run C: 3 more on #3 at the same time 0.999 pushes/s each; run D: 0.999 pushes/s each |
| 5th client | refused at the TLS admission (connection reset) | run C: "busy, retry" 155 times (every ~5.7 s, a resumed TLS handshake each), in 2 s after a client left, then 1.001 pushes/s; run D: 156 times, in 2 s after a client left, then 1.001 pushes/s |
| heap minimum since boot | 16.4 kB (node with the clients) | run C: #9 (4 + 5th) 26.8 kB, #3 (3 clients) 43.5 kB, #1 / #4 59.0 / 57.7 kB; no allocation failure, no TLS refusal; run D: #9 31.9 kB, #3 41.6 kB, #1 / #4 53.0 / 60.1 kB; no allocation failure, no TLS refusal, receive queue ≤ 6 of 12, no drop |
| resets | 0 | 0 |
| STOP on the members (128-cue lists, STOP inside the list) | median 4.0 ms, 90 % 7.0, max 7.5 ms | median 3.6–3.8 ms, max 4.9 ms; with 6 web clients on #1 + #9: median 3.6–4.0 ms, max 4.8 ms |
| cue lateness (fleet starts, 5 cues per node) | 0–6 µs (soak ≤ 3 µs) | 0–8 µs (12 starts); with 6 web clients 0–3 µs (10 starts) |
| clock residuals of the members | −30 … +50 µs (soak) | −40 … +60 µs; with 6 web clients −60 … +100 µs (median 0; the +100 on #9 with 3 clients) |

* Host test of the delta (`build/fleet_web/deltatest/run.sh`): 4 × 1500 random records + the 61 fleet records recorded
  during 3 fleet starts (states scheduled / running / done, live flags, 6 root-key changes → full records): every merged state
  equal to the record.
* Run A (30 min, the build before the review fixes, 4 clients + a 5th on #1): 0.994–1.004 pushes/s per client, the 5th
  retried 101 times and got in when a client dropped, but the heap minimum was **19.8 kB** (a send 20 kB deep) → the gates
  above. Later 5-min runs on #1 were RF-limited (the Pi saw #1 at 53 % signal; the old build on #1 did as badly then:
  0.87–0.98 pushes/s with TCP retransmission gaps of 3–7 s), so the 30-min runs moved to #9 (97 %) and #3 (65 %).
* Two runs were aborted and fixed: a full-record gate of 3 × the message starved new clients (they got nothing for a minute);
  the page's polling while its socket waited for the first record kept extra TLS sessions open (see above).

**Independent review (2026-11-29, fresh agent, `build/fleet_web/review.diff` + this document), fixed:**
1. (high) The page could hold two of the 4 slots: a slow ticket fetch let the 500 ms timer start a second `wsOpen`, the
   handlers used the global socket, and the orphaned socket kept its slot (the server had no receive-side liveness) → one
   `wsOpen` at a time, every handler checks that its socket is the current one; the node drops a client that sent no frame
   for 20 s (the page sends `p` every 5 s, also from the message handler).
2. (medium) With little heap, one client that needed the full record forced a new build every 250 ms tick (everyone owed
   again) and the `break` in the send loop held back the delta clients behind it → `continue`; a tick that is not due builds
   for a full-record client only when the build + its full send fit.
3. (medium) The delta build could go below the reserve (record + a delta buffer of the record's size + old and new hashes
   were not in the build gate) → delta buffer capped at 4 kB (a bigger delta: the full record), the gate counts the record
   and the larger of the mesh snapshot and the delta work.
4. (medium) A poll (also after every alarm acknowledge) reset the page's sequence, and the server ignored `f` within 2 s of
   the last full record: up to ~3 s without fresh data → a polled record is only taken while the live link does not
   deliver, the acknowledge no longer polls while live, and `f` always marks the client (the full record comes with the next
   due tick; at once at most every 2 s).
5. (low) Dead clients kept their slot longer (small deltas fill no TCP buffer) → item 1.
6. (low) A client that got the full record between two 10-s points could keep a newer alarm-history value that went back to
   the old one → when any client gets the full record, all leaves are compared (the base holds the current record).
7. (low) A 32-bit hash collision would hide a change until the next full record → checked offline: none among 430 371 values
   of the small fixed sets (states, statuses, roles, live / fault lists, numbers; `deltatest/collide.py`); full record every
   30 min.
8. (low) The node page kept polling `/api/status` while "busy" → not while busy.
9. (low) A failed merge left the page's state half-merged → the merge works on a copy.
10. (low) `rxQueueMax` did not count frames put to the front (STOP) → counted.
11. (low) Stacks: the console task's certificate work at a first boot / access rotation was not covered by the 6 kB
    measurement → bench `tlstest` measured ~5 kB there (also checked: the derived certificate + key are byte-identical to the
    ones in use) → console task 7 kB; network event task 3 kB (hotspot station events run there).
12. (low) The 4 kB log ring fitted the event list only when empty → 5 kB.
Comment / text mismatches (5 min vs 60 s full interval, mesh stack comment, "no polling" vs the node page, overflow as a
reason for a full record) corrected.
Also checked after the fixes: the served page's script parses (`node --check` on the script of `webui.h`), and in the mock
preview (`fw-ui-mock-fleet`) the page merges a delta into its tiles, refuses a delta of another base (asks with `f`) and shows
the busy banner.

**Open (web capacity):**
1. RF limits the push rate, not the firmware: on #1 (the Pi saw its AP at 53 % signal) TCP retransmissions gave 3–7 s gaps and
   0.87–0.93 pushes/s with 4 clients — the build before this work did the same there that hour. Phones were not tested
   (the Pi stood in, power save on); hidden-tab throttling of real browsers is covered by the keep-alive from the message
   handler but was not seen in a browser.
2. Heap margin with 4 clients + a 5th retrying: minimum 26.8 kB (target 25 kB). More load on one node (several pages on "This
   node", which polls the 9 kB `/api/status` every second over a request connection; many polling clients) is refused with
   503 / "busy" rather than going lower: such pages update less than once per second.
3. (§12i: measured, all within the limits.) Not measured on the reduced stacks: the network event task (3 kB) during a hotspot loss / rejoin, the HTTPS task (8 kB)
   during join / removal / rotation requests (4.4 kB used in every measured path), the console task at a real first boot
   (`tlstest` measured the same functions one call level higher: 2.2 kB left of 7 kB).
4. Root keys that appear while live (show state, live lock) make the record go out in full at those transitions (6 of 61
   records during 3 fleet starts); the 4 kB delta cap sends the full record for very large fleets (the `links` array grows
   with the square of the nodes).
5. The clients' own merge check (`checks` / `bad` in the client lines) compares the merged state with a full record that
   came one record later: during fleet starts it differs legitimately; the host replay of real records is the proof.
6. Clock residuals are noisier with 3 web clients on a member (−60 … +100 µs, median 0); the cue timing is not affected
   (0–3 µs).

## 12i. Task stacks under every operation, "This node" without polling (2026-11-29)

What `stacks.cpp` (new), `net.cpp`, `safety.cpp`, the sketch and the page changed; measured on the 4 C3 SuperMini of
`nodes-31C9` (all FAULT, no firing board), show build c3a91fcc16bc. Reference: firmware README "Task stacks". Tools and raw
data: `build/fleet_stack/` (see its `devices.txt`). Open point 3 of §12h.

**High-water marks that outlive a reset.** FreeRTOS keeps per task the lowest free stack since the task started; it is lost
at every reset, and a fleet update, a WiFi + certificate rotation and a join end in one. `stacks.cpp` keeps, per task name,
the lowest mark seen on this build since power-on in RTC memory (no static DRAM; kept over software, watchdog and panic
resets, a new record at power-on or with another build). The record of the build before (up to its last reset) is kept too:
a fleet update receives, verifies and sends on the old build. Samples: every 5 s by the console task (not while armed,
arming or a sequence runs; at priority 1 so the scans never hold the mesh, WiFi or web tasks), at every `/api/diag` and USB
`stacks`, and right before every planned reboot (safety task: `reboot_step`, USB `reboot`, factory reset). The periodic
sample reads the 12 known tasks one by one (`uxTaskGetStackHighWaterMark`, preemptible); the enumeration of all tasks
(`uxTaskGetSystemState`) suspends the scheduler for the scan of every stack (3.7 ms measured: too long for every 5 s) and
runs only on request.
* `/api/diag`: `tasks` (now, as before), `tasksWorst` {boots, samples, sampleUsMax, list [name, lowest]}, `tasksPrevBuild`
  {build, boots, list}, `stackSizes` (our five tasks). USB `stacks` (all builds): now / lowest per task with priority and
  size, the previous build in one line; `stacks clear` starts the record again.

**Operations (in this order, one boot per step unless noted; the Pi as client on the node APs and as the hotspot):**
1. Hotspot: stored via #9, the Pi's wlan0 as hotspot on channel 11 → master #4 connected (41 s), API over the hotspot
   (`nodes.local`); hotspot off 50 s (loss) and on again → reconnected (ups 2, losses 1), API + diag over the hotspot;
   off, cleared.
2. Channel switch over the Mesh API (`POST /api/channel` via #9): 11 → 6 → 11 (the Pi back on the AP after 16 s / 8 s).
3. Manual rekey on master #4 (`POST /api/rekey`, key only): key v12 → v13, all present, no key mismatch.
4. Black box of all 4 nodes collected through #9 (one keep-alive connection, 5 min 49 s).
5. USB console on #1 and #9: `help info events mesh meshm fleet cmdres "cmd all status" ota mesh fleet meshm stacks`.
6. Removal of #9 on master #4 (`POST /api/remove`): WiFi + certificate rotation (access v7 → v8), coordinated restart of
   all nodes (certificate derived in `setup()`), #9 factory-reset itself; join of the same board through #4 → #10 (USB).
7. "This node" page on #10 in a headless browser (45 s, see below).
8. Fleet update through #10 to the bench twin b76a21243bfd (the members receive and verify on the measured build; read back
   as `tasksPrevBuild`), then back to the show build (single node #10 first, then the fleet).

**Lowest free stack (bytes) per task, all 4 nodes, from the records:**

| task (size) | idle after boot | after 1–5 (hotspot, channel, rekey, black box, USB) | after 6–7 (removal + rotation, join, page) | fleet update (prev. build record) | worst | limit |
|---|---|---|---|---|---|---|
| loopTask / console (7168) | 4000–4012 | 4000–4012 | **2992** (#4; certificate derived at the boot after the rotation; #1 3052, #3 3036) | 2992 | 2992 | 1024 |
| safety (8192) | 5688–5692 | **2824** (#1, #9: USB `status` / `events` / `info` run in this task; #3 / #4 5688) | 2824 | 2824 | 2824 | 2048 |
| mesh (8192) | 3476–4796 | 3476–3788 | **2324** (#10: removed, factory reset, joined; master #1 2672) | 2324 | 2324 | 2048 |
| httpd / HTTPS (8192) | 3756 | 3756 | 3756 | 3756 (origin #10: upload + signature check) | 3676 (bench, #1) | 1024 |
| arduino_events (3072) | 2496–2500 | **2020** (master #4: hotspot connect, loss, reconnect) | 2020 | 2020 | 2020 | 1024 |
| esp_timer (8192) | 7832–7848 | 7832 | 7832 | 7816 | 7816 | 1024 |
| wifi | 4784–4868 | 4784 | 4784 | 4784 | 4736 | 1024 |
| tiT (lwIP) | 3800 | 3720 | 3720 | 3720 | 3720 | 1024 |
| sys_evt | 3784–3840 | 3656 (#4, hotspot) | 3656 | 3656 | 3656 | 1024 |
| mdns | 2960–2964 | 2916 | 2916 | 2916 | 2864 | 1024 |
| Tmr Svc / IDLE | 3832 / 2064 | same | same | same | 3832 / 2064 | 1024 |

* Every task kept ≥ 1 kB in the worst case observed, safety (2.8 kB) and mesh (2.3 kB) ≥ 2 kB: **no stack changed**, so the
  4-client heap test was not repeated (no RAM moved; static RAM 87.6 → 87.7 kB: the 12 task handles of the sampler).
  Heap minimum since boot in these runs ≥ 46.5 kB (#10 during the join and the page test).
* Tightest margins: mesh on a node that is removed and joins again (2.3 kB of 8 kB, 0.3 kB above its limit), safety with the
  USB console's `status` / `events` (2.8 kB). The network event task used ~1 kB of its 3 kB at a hotspot loss / reconnect.

**"This node" without polling `/api/status`.** The page polled the 9 kB `/api/status` every second over a request connection
(needs 54 kB free; 503 under load). Now, with the live socket open, it asks every second over that socket (`r … GET /api/nstat`)
for a **compact status** (~1.2 kB: state, voltages, arming, sequence, WiFi clients, the 24 channel tiles as arrays `[cls, v, r,
fired, firedAgo, res, fms, ovr, elig]`, `rev`), and fetches the full status (also over the socket) only on entering the tab,
after an action, every 60 s and when `rev` changes (a hash of what the compact form leaves out: settings, fault texts,
self-test, battery, per-channel test results and pulse minimum, the newest event; at most every 2 s). Without a socket it
polls `/api/status` as before. A busy node answers 503 over the socket (compact status needs 40 kB free, full 54 kB): the page
keeps its state and asks again the next second. `GET /api/nstat` also exists as a plain request (session).
* Mock preview (`fw-ui-mock-fleet`, sound off, tab closed afterwards): 1 compact status per second over the socket, the full
  one only at a rev change (the mock's new event every 20 s) and on entering the tab; tiles, events and device values update.
* Node #10 (headless Chromium through an SSH tunnel to the Pi on #10's AP, 45 s on the tab): 44 compact status answers
  (1199 bytes each), 1 full status, **0 HTTP requests**, 0 busy answers, 24 tiles rendered, no page error.

**Open (stacks):**
1. The marks are the worst *observed*: not measured with the firing board (arming, real pulses, a running list on a
   loaded node), at a real first boot (setup mode, certificate generation) and with a 24-node fleet (bigger roster and
   records in the mesh task).
2. The mesh task is 0.3 kB above its 2 kB limit after a removal + join; if a later change adds stack use there, raise it to
   9 kB (heap cost 1 kB).

