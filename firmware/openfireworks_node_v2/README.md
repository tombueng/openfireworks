# OpenFireworks v2 respin 3 — node firmware (ESP32-C3 SuperMini)

Status 2026-11-22: **written, compiled (0 warnings), three independent desk reviews, never run** — no board
is built yet. 2026-11-28: onboarding, fleet mesh, join, replicated config, fleet time, fleet update tested on 4
bare C3 SuperMini (no firing board: every node in FAULT), see "Fleet mesh". Phase 4 (master election, relay,
2-way fleet time, STOP flood, remote commands, fleet record, fleet-wide sessions, key rotation) tested on the
same 4 boards 2026-11-28, see "Fleet phase 4". Phase 5 (fleet web UI, WebSocket push, alarms, black box, TLS buffers
on demand, fleet-update repair) tested on the same 4 boards 2026-11-29, see "Fleet phase 5"; phases 6a, 6b, 7 and a
hardening pass with a 2-hour soak followed the same day (see those sections). Everything that depends
on hardware is untested; see "Untested" at the end.

Binding rules: `docs/RESPIN3_BUILD_AND_FIRMWARE.md` §6. Pin map: `tools/circuit/sheet_v2.py` (checked
against the schematic netlist).

## Three builds

| build | command | contains | flash it when |
|---|---|---|---|
| **bring-up** | `firmware/build.sh` | safe boot, self-tests, continuity, ADC/LED/bench-ledstep commands. **No arming code, no network** (FW_ARM is never driven high). | first, for §5 steps 1–9 and the boot-glitch scope test |
| **bench** | `firmware/build.sh bench` | show firmware + `bench armedge` / `bench jack` | after bring-up passed: §5 step 10 (first fire on dummies), arm-edge Vgs test, 50 × jack pulses |
| **show** | `firmware/build.sh show` | arming, firing, cue sequences, live channel monitor, SoftAP (setup mode / fleet AP) + HTTPS web UI | only after the bench build passed all of the above **on that board** |

Flash with SW1 off (USB only): `firmware/build.sh [show|bench] upload /dev/ttyACM0`.

```bash
firmware/build.sh show
```

Toolchain: `arduino-cli`, core `esp32:esp32` **3.3.12**. FQBN
`esp32:esp32:esp32c3:CDCOnBoot=cdc,CPUFreq=160,FlashMode=qio,FlashSize=4M,PartitionScheme=custom,DebugLevel=none`
(the partition table is `partitions.csv` in this folder, see "Firmware update").
`CDCOnBoot=cdc` is required (the sketch `#error`s without it): the console is USB-Serial-JTAG; UART0 must
never start (its pins are GPIO20 = FW_ARM and GPIO21). `build.sh` also writes `build_info.h` (source hash,
shown in the UI) and links with `-Wl,--wrap=esp_panic_handler_feed_wdts` (pins released at the very start
of a panic). Outputs: `build/fw_v2/<build>/`. Sizes 2026-11-29 (phase 5): show 1.46 MB of the 1.69 MB app slot, static RAM 96 kB (+ 4 kB RTC memory for the black
box). Show/bench builds link with `--wrap` for nine mbedtls functions (`tlsdyn.cpp`, see "Fleet phase 5").

## First start of a show/bench build (setup from a phone, no USB needed)

Design: `docs/FLEET_DESIGN.md` §4 (phase 1: a fleet of one).

1. Power the node. An **unconfigured** node (no admin password) opens an **open, visible** WiFi
   `node-XXXX-setup` (XXXX = end of the chip MAC), on the channel of a fleet it sees nearby (else channel 1).
2. Join it with the phone. A captive portal opens ("Tap here to continue"; if not, open
   `https://192.168.4.1/` in the browser). Accept the self-signed device certificate once.
3. On the setup page choose the **admin password** (twice; optional: empty = the web UI needs no sign-in, then
   anyone on the WiFi can arm and fire) and, optionally, the phone
   hotspot (name + password; the master joins it, see "Fleet phase 6b"). **Save**.
   To add the node to an existing fleet instead, do **not** save: see "Fleet mesh" (the page shows the join
   code for that).
4. The page shows the fleet WiFi **`nodes-YYYY`**, its generated password (copy button) and a WiFi QR code
   for other devices. About 3 s later the node reboots (never while armed) as that WiFi: visible, WPA2.
5. Join `nodes-YYYY`, open `https://192.168.4.1/` (or `https://node-XXXX.local/`), sign in with the admin
   password.
6. The power-up self-test runs automatically ~1–3 s after boot (after the WiFi is up). Arming is refused
   until it has passed.

Until step 3 is saved anyone near the node can set it up (accepted, design §11). The setup creates the
fleet identity: fleet id (32 bit), fleet secret (32 random bytes, for the mesh phases), node number 1, the
fleet SSID `nodes-YYYY` (YYYY from the fleet id) and a 12-character WiFi password (no 0/O/1/l). USB `wifi`
prints the mode, SSID, password and the QR payload at any time. A node flashed over a pre-fleet firmware
that already had an admin password keeps it and gets a fleet identity at the first boot (WiFi credentials
printed once on USB, `wifi` repeats them).

**Password lost / take the node over / give it away:**
- USB `setpw <password>` — set the admin password of your choice (up to 64 characters, no other rules; echo masked;
  refused while armed); all web sessions end. `setpw` alone clears it: the web UI then needs no sign-in (the page
  signs in by itself).
- USB `wifiap <name> <password>` — this node's WiFi name (1..15 characters) and password (8..23: WPA2 needs at
  least 8); the node reboots. Every node of a fleet needs the same name and password (set it on each over USB;
  the mesh finds the other nodes by this name).
- USB `resetpw` — new random admin password, printed once (also in FAULT; refused while armed); all web
  sessions end.
- USB `factoryreset YES` — erases the admin password, fleet identity, WiFi and hotspot credentials and
  settings (name, pulse, `armbutton` back to defaults); keeps the birth serial and the TLS certificate;
  reboots into setup mode. Refused while armed.
- **BOOT button**: power the node on (do *not* hold BOOT while powering up — GPIO9 low at reset starts the
  ROM download mode), then, within the first **2 minutes**, hold BOOT for **10 s** without letting go. After
  1 s both head LEDs blink white and the channel LEDs fill up as a 10 s progress bar; at 10 s all LEDs go
  white and the node reboots into setup mode. Releasing earlier cancels. Works in SAFE and FAULT, not while
  armed, while arming or while a web arm request waits for its BOOT press.

## Firmware update over WiFi (signed) and partition table

`partitions.csv` (4 MB): `nvs` 0x9000 (20 kB, same place as before: the identity survives), `otadata`
0xE000, `app0` 0x10000 and `app1` 0x1C0000 (1.69 MB each), `blackbox` 0x370000 (512 kB, data subtype 0x99,
the black box, see "Fleet phase 5"), `coredump` 0x3F0000 (64 kB). Changing the
table needed one USB flash per board; everything after that can go over WiFi.

- `build.sh` signs every build with the owner's key `private/ota_signing_key.pem` (ECDSA P-256, not in the
  repository): `build/fw_v2/<build>/openfireworks_node_v2.ota.bin` = 128-byte header (magic `OFWOTA01`,
  length, DER signature over SHA-256 of the app image) + the app image (`firmware/sign_fw.py`). The public
  key is compiled in (`ota_pubkey.h`). A new key pair needs one USB flash per board.
- `POST /api/ota`, body = the `.ota.bin` (`Content-Type: application/octet-stream`). Setup mode: header
  `X-OTA: 1`, no login (the signature is the protection; unconfigured fleet nodes must be updatable).
  Configured: admin session + `X-CSRF-Token`. Refused while armed or arming (flash writes); arming is blocked
  during the upload. The image streams into the inactive slot; only after length, signature and the IDF image
  check passed does the boot slot change, then the node reboots (RTC reset) after 2 s. Unsigned, tampered or
  foreign-key images are refused and nothing changes.
  ```bash
  curl -k -H "X-OTA: 1" -H "Content-Type: application/octet-stream" \
       --data-binary @build/fw_v2/show/openfireworks_node_v2.ota.bin https://192.168.4.1/api/ota
  ```
- Rollback (bootloader, `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` in the core): a new image boots as "pending
  verify" and confirms itself only when its network is up and its mesh ran for 30 s (`ota_mark_valid`; without
  a mesh: when the network is up); if it crashes or resets before that, or its network does not start (it then
  reboots itself), the bootloader starts the previous image. Note: opening the USB serial port resets the C3;
  doing that in the first 30 s of a new image rolls it back (seen in the test: a serial logger that reconnected
  at once after the update reboot; `build/fleet_p23/serlog.py` now waits 40 s before reopening).
- USB `ota` prints the running slot and its state, version, build hash and the next slot; `/api/status`
  has `build` and `slot`. No downgrade protection: any image signed with the owner's key is accepted.

## Fleet mesh (ESP-NOW), adding nodes, diagnostics

Design: `docs/FLEET_DESIGN.md` §3–§8 (phases 2–4 implemented, tested on 4 C3 SuperMini 2026-11-28). Code:
`mesh.cpp/h` (own FreeRTOS task, priority 6: below the safety task 24 and the WiFi task 23, above the web
server 5; the ESP-NOW callbacks only queue; NVS writes only through `safety_nvs_begin()`), `identity.cpp`
(roster, replicated config, join store), `net.cpp` (API, fleet certificate).

**Radio.** ESP-NOW broadcast on the AP channel (1), 802.11b 1 Mbit/s. Every frame: 20-byte header (magic
`OF`, version 1, type, fleet id, src number, dst number (0 = all), TTL, flags = fleet key version, 64-bit seq) + payload.
Fleet frames are sealed with AES-128-GCM (16-byte tag, header = AAD) under
`K_mesh = HKDF-SHA256(fleet secret, info "ofw-mesh-v1")`; nonce = src number ‖ low 3 bytes of the sender's
AP MAC ‖ seq, seq = boot epoch (NVS `mboot`, +1 every boot, written and read back — without it the mesh does
not start) << 32 | frame counter, so a nonce never repeats, even if two devices ever had the same number; a
64-frame sliding replay window per source. Relays seal anew (hop by hop). Frames from a number marked removed in the roster
are dropped. Join frames are plain (serial + X25519 public key), their payload parts are sealed with K_join.

| type | rate | content |
|---|---|---|
| `HELLO` 0x01 | 250 ms ± 25 ms | hello seq, role (master, client connected), safety state, uptime, cfg version + CRC, master, time follow-up (hseq + send-done time of an earlier HELLO), own rx table (per neighbour RSSI EWMA (1/8) + delivery ratio) |
| `LSA` 0x02 | 1 s ± 50 ms, flooded TTL 3 (5–40 ms jitter, de-duplicated by origin + lseq) | origin's rx table: every node has the full link matrix |
| `CTL` 0x03 | on demand | radio test controls (`/api/meshctl fleet=1`, or `node=<n>`: only that node) |
| `ROUTE` 0x05 | on demand | routed unicast (≤ 2 relays, next hop in dst): STATUS, PING/PONG/follow-up, CMD/ACK/RESULT, key ACK (see "Fleet phase 4") |
| `STOP` 0x06 | on demand, flood | STOP from a client / USB; every node stops and rebroadcasts 3× |
| `HANDOVER` 0x07 | takeover, flood 3× | old master → new master, new epoch |
| `PRESS` 0x08 | flood 3× | BOOT press on any node while an arm request is pending somewhere |
| `FLEET` 0x09 / `FLEET_TXT` 0x0A | 1 s, master flood | fleet record (every node's status, session clock) / one node's name, fault, build per second |
| `NODEKEY` 0x0B | 3 s for 1 min after boot, then 10 s, flood | the node's long-term X25519 public key |
| `REKEY` 0x0C | key rotation, flood | new fleet secret wrapped for one member |
| `CFG_REQ` 0x21 / `CFG_DATA` 0x22 | on a better config version | replicated config in 180-byte chunks, CRC-32 checked |
| `JOIN_CMD` 0x23 / `REMOVE_CMD` 0x24 | on demand, to the master (3×) | join / remove requested on a non-master node |
| `OTA_BEGIN` 0x30 / `OTA_DATA` 0x31 / `OTA_QUERY` 0x32 / `OTA_STATE` 0x33 / `OTA_COMMIT` 0x34 | fleet update | see "Fleet firmware update"; `OTA_DATA` is a 1068-byte ESP-NOW v2 frame (1024 data bytes) |
| `JOIN_REQ` 0x40 | 1 s, unconfigured nodes | birth serial + X25519 public key (new key pair every boot) |
| `JOIN_OFFER` 0x41 | 400 ms until acked | target serial + key fingerprint, master's ephemeral X25519 key, join id, number, size |
| `JOIN_CHUNK` 0x42 | on ack | bundle chunk (180 B) sealed with K_join |
| `JOIN_ACK` 0x43 | 300 ms / after 4 chunks | received-chunk bitmap or DONE / ERROR, GCM tag under K_join (proves the key) |

**Link quality.** Delivery ratio = received HELLO sequence numbers in the last 32 slots (8 s); slots after the
last reception count as missed once 1.5 periods have passed. A node is **present** while a HELLO came in the
last 3 s, otherwise **missing** (event `mesh: node #n missing` / `present` / `rebooted`, the last from an
uptime that went backwards). `/api/mesh` lists every directed link `{rx, tx, rssi, dr}`: own measurements plus
the rows of the other nodes (from HELLO and LSA).

**Fleet time (design §7).** Fleet time = the master's `esp_timer` + its offset (0 on the first master; a new
master keeps the offset it had as a member, so the fleet time base continues across master changes). Every
HELLO carries a follow-up: the hseq of an earlier HELLO of the sender and the fleet time its ESP-NOW send
callback reported that frame as sent. A member pairs it with its own receive-callback time of the same HELLO
(one-way sample = fleet − local) and keeps the median of the last 8 (2 s). Phase 4 adds the **2-way ping**
(see "Fleet phase 4"), which is used while valid; the one-way value is the fallback (direct neighbours of the
master only). Synced = one-way samples from the current master in the last 3 s, or a valid 2-way fit (the
master is always synced).
`/api/diag` → `mesh.sync` (offset, sample spread, fleet time) and `syncLog` (fleet time at which this node
received the last HELLOs of the other non-master nodes: the same (src, hseq) on two nodes is one radio event,
so the difference of their entries is the clock disagreement). Measured (master #1 vs member #5, both on USB,
6 × 31–33 common events): member − master median −95 … −215 µs, extremes −353 / +7 µs; sample spread on every
member 60–125 µs (phase 3, one-way only; phase 4 numbers below).

**Module LED (GPIO8, blue, active low; input level before use reads 1 on all four boards).** Driven by the
mesh task only, on the fleet clock (the task waits the last ≤ 2 ms before an edge in a busy loop; measured
edge lateness ≤ 0.3 ms):

| pattern (period 2 s, fleet time) | meaning |
|---|---|
| 50 ms flash at every multiple of 2 s | synced member of the fleet — all nodes flash together |
| + a second flash at +250 ms | this node is the master |
| + a flash at +500 ms | a phone/PC is on this node's AP or holds a web session here |
| 4 Hz blink (125 ms on / off, local clock) | not synced: unconfigured (setup mode) or no master heard |

`/api/mesh` → `nodes[]` shows per node `role` (master/member) and `client` (own entry: `clients`, `session`).

**Master.** Elected (phase 4, see "Fleet phase 4"). Joins and removals are executed on the master; a node that
is not master forwards them.

**Replicated config** (`CfgBlob`, versioned by `cfg_ver`): admin salt + hash + password version, hotspot
credentials, roster (number → birth serial, joined (UTC s from the browser), removed flag), next never-used
number. HELLO carries (version, CRC-32); a node that sees a better pair (higher version, or same version and
higher CRC) pulls it (`CFG_REQ`), checks the CRC and **merges** it (`id_cfg_merge`, never while armed):
roster union by number (removed stays removed), highest next number, the password with the higher password
version, and if the result differs from what came in, version = max + 1 so the fleet adopts the merge. So
two changes at the same time (a join on the master, a password change elsewhere) both survive. The master
bumps the version for joins and removals; a password change on any node bumps it there (`id_pw_set`: salt,
hash, password version and config version in one locked step — a half-updated pair once replicated a
password that matched nothing, found in the test). Adopting a new
password hash ends the web sessions on that node. A node that finds itself marked removed factory-resets itself
and reboots into setup mode.

**Fleet certificate.** The founder (#1) creates one EC P-256 certificate for the fleet at its first configured
boot (CN = fleet SSID, SAN IP 192.168.4.1, `nodes-XXXX.local`, `nodes.local`; NVS `ftlscert`/`ftlskey`) and
every node that joins gets it in the bundle, so all members present the **same certificate** (the browser
accepts it once). A factory reset removes it (the device certificate of setup mode stays).

**Adding a node (no USB):**
1. Power the new node (unconfigured: it opens `node-XXXX-setup` and announces itself with `JOIN_REQ`). Its
   setup page shows a **join code** (`abcd-ef01`, fingerprint of its X25519 key) — do not save the setup form.
2. On any member: `GET /api/candidates` → `{candidates:[{serial, name, code, rssi, ageMs, conflict, stale}]}`.
   Compare the code with the new node's setup page (a node that rebooted announces a new key; its old entry is
   `stale` and only keys heard in the last 5 s can be joined).
3. `POST /api/join serial=<serial>&t=<browser epoch ms>` (session + CSRF) → 202. The master derives
   `K_join = HKDF(X25519(eph_master, new_pub), salt = new_pub ‖ master_pub, "ofw-join-v1")` (the offer names
   the target by serial + 64-bit key fingerprint; the new node accepts one key agreement per 2 s and does not
   drop a join that is making progress for a new offer), assigns the next
   never-used number and sends the bundle (fleet identity incl. secret, admin salt + hash, fleet TLS
   certificate + key, AP and hotspot credentials, settings, roster with the new entry and cfg_ver + 1) in
   chunks; the new node checks every chunk's tag, stores everything (`id_join_store`), acks DONE and reboots
   as a member; the master then commits the roster. Measured: 1.2–1.3 kB in 7–8 chunks, offer to "joined"
   in **190 ms**; the new node is back as a member ~3 s later.
4. Refused (409 / event): unknown or ambiguous candidate (two keys for one serial heard), serial already an
   active member, roster full (24 entries / number 99), the join runs on a non-master (forwarded instead).

**Removing a node:** `POST /api/remove num=<n>` (session + CSRF). The master marks the entry removed (the
number stays used), bumps the version; the removed node adopts it, factory-resets itself and reboots into
setup mode. The master cannot remove itself. Refused while the fleet is live or a key rotation runs. Then the
master rotates the fleet key for the remaining members (see "Fleet phase 4"); the WiFi password, the fleet
TLS key and the admin password are not changed (open point, design §12).

**API (configured: admin session; JSON, no secrets).** `GET /api/mesh` (self, master, fleet id, SSID, config
version/CRC, radio mode, `nodes[]` with present / lastSeenMs / rssi / dr / HELLO counts / gaps / reboots /
uptime / state / cfg version, `links[]`, `roster[]`, election, routes, time, last STOP, key state: see "Fleet
phase 4"), `GET /api/fleet`, `POST /api/cmd`, `GET /api/cmd`, `POST /api/rekey`, `GET /api/candidates`,
`POST /api/join`, `POST /api/remove`,
`POST /api/meshctl [lrrx=0|1][&lrtx=0|1][&hello=0|1][&rxdrop=<pct>[&rxmask=<hex>]][&revert=<s>][&fleet=1|&node=<n>]`
(radio tests, RAM only, a reboot restores the defaults; every non-default setting reverts, default 5 min).
**`GET /api/diag`** — remote diagnostics without a serial console: build, slot, pending-verify, uptime, heap
(free / minimum / largest block), mesh stack reserve, reset reason, mode, state, all mesh counters (tx/rx per
type, auth failures, replays, queue drops, airtime and CPU estimate, HELLO send gaps, scheduling gaps),
neighbours, fleets heard, join state and the whole event log. Configured: admin session; **setup mode: header
`X-Diag: 1`, no login** (read-only, no secrets; a foreign page cannot send the header without a CORS
preflight, which is never answered). USB: `mesh` (= /api/diag), `meshm` (= /api/mesh), `meshctl <lrrx>
<lrtx> <hello> <revert_s> [1 = fleet]` (-1 = unchanged).

**Fleet firmware update (design §9a).** `POST /api/ota` with header **`X-Fleet: 1`** (admin session + CSRF,
same signed `.ota.bin`) on any member: the node verifies and stages the image in its own inactive slot
(answers 202), then the mesh task announces it (`OTA_BEGIN`: session, length, the signed 128-byte header) and
broadcasts the app in 1024-byte chunks (ESP-NOW v2, sealed with K_mesh) every 20 ms to all present members at
once. Receivers (only while disarmed; `safety_nvs_begin` held for the whole session, so no arming meanwhile)
write each chunk at its offset into their inactive slot (a 4 kB sector is erased when its first chunk
arrives), in any order. `OTA_QUERY` rounds collect every member's state and up to 80 missing chunk numbers;
the origin repeats what is missing (everything for a node that missed > 300). A complete receiver checks the
header, SHA-256 against the ECDSA signature and the IDF image structure itself (`ota_verify_partition`). When
every member is ready (or failed / silent for 20 s), `OTA_COMMIT` names a fleet time 4 s ahead and every ready
node switches its boot slot and reboots at that fleet time — all together (the fleet is down ~3 s once instead
of one node after another; each node keeps its own rollback). Status: `GET /api/ota/status` (receiver state of
this node; on the origin every member's state, chunks, rounds) and in `/api/mesh` (`ota`). A web upload is
refused while a fleet update runs on that node. The fleet-update buffers (~9 kB) are allocated at the first
fleet update and freed by the reboot that ends it. Measured, 4 nodes, 1.33 MB image (1303 chunks): upload to
the origin 20 s, then 1303 frames in 26 s + 3 repair rounds (236 frames) → all three members verified after
38 s, common switch 4 s later; 1539 frames in total; receiver CPU 12 %, origin airtime 13 % during the update.
Second run with node-F67C (#4, weaker links) as origin: 100 s, 10 rounds, 4208 frames (members that missed
> 300 chunks got full passes again). Both runs: every node on the new build in the other slot, confirmed.
While the upload's TLS session is open the origin has no heap for a second one (status polls fail
meanwhile: poll another node). Build helpers: `build/fleet_p23/ffota.sh` (via the Pi).

**Firmware confirmation with the mesh.** A new image is confirmed (rollback cancelled) only after its mesh ran
for 30 s (a mesh crash before that rolls back). Crash guard: three panic / watchdog resets in a row (each
within 2 min of boot) start the next boot without the mesh, so the node stays reachable for an update.

**Manual power-cycle test (owner; needs hands on the power supplies):** with the fleet running, (1) pull
one node's power for 10 s: every other node logs `mesh: node #n missing` after 3 s, `/api/mesh` shows it
`present: 0` with `lastSeenMs`; plug it back: `present` again within ~3 s, same number, same SSID and
certificate, its LED back in step with the others within ~2 s (4 Hz until synced). (2) Power all nodes off
and on in any order: the numbers, roster, config version and certificate stay; the lowest present number is
master. Tested here without hands: reboots by update, USB `reboot`, `meshctl` HELLO pause (missing → present).

**Measured on 4 nodes (desk, 0.3–3 m apart, all FAULT without a firing board; numbers from `/api/diag`):**
- Overhead per node: 6.3–7.5 frames/s sent (4 HELLO + 1 LSA + ~2 LSA relays), 16–22 frames/s received,
  own airtime ≈ 0.65–0.75 % (estimate), mesh task CPU 1.3–1.6 %, mesh stack reserve ~3.1 kB of 7 kB, idle
  heap 84–89 kB (largest block 73 kB); during one HTTPS session 38 kB free, largest block 23–25 kB (a TLS
  session takes ~45 kB).
- Delivery ratios on the desk mostly 0.9–1.0 at −36 … −78 dBm; one asymmetric link (node-A2C0 → node-F67C,
  −50 … −58 dBm, 0.4–0.8 while the reverse is 0.94–1.0) made F67C see A2C0 as missing at times, so with the
  phase-3 master rule it picked another master: real election (phase 4) must use both directions (ETX).
- Web: HTTPS fetch (new TLS session each) median 0.65 s with the mesh, 0.63 s with HELLO/LSA paused on all
  nodes; ping 9.5 / 11.2 ms — no measurable difference.
- Mesh priority 4 (below the web server) let a TLS handshake / PBKDF2 login delay the HELLOs by up to 1.4 s
  (seen as delivery dips at the neighbours); priority 6 holds the HELLO period to ≤ 284 ms.
- **Long Range: not usable with the phone AP.** `esp_wifi_set_protocol(WIFI_IF_AP, b|g|n|LR)` (needed to
  receive LR frames) made every fleet AP disappear from the Pi's scans (station dropped, no reconnect) until
  the bit was cleared. ESP-NOW TX at LR 250 kbit/s (with the LR bit, tested over USB) also gave no better
  delivery on the desk (one weak node 0.13–0.50 vs 0.72–0.87 at 1 Mbit/s) at ~3× the airtime (1.8 %).
  Default: LR off, 802.11b 1 Mbit/s (`OFW_MESH_LR_RX/TX` = 0).

## Fleet phase 4: election, relay, fleet time, STOP, remote commands, fleet record, sessions, keys

Design: `docs/FLEET_DESIGN.md` §5–§8, decisions in §12 ("phase 4"). Code: `mesh.cpp` (section "phase 4"),
`net.cpp` (sessions, `/api/fleet|cmd|rekey`), `safety.cpp` (live flags, tagged commands, remote BOOT press),
`identity.cpp` (node key, pins, key store, boot-epoch marks). Tested 2026-11-28 on the 4 C3 SuperMini of
`nodes-31C9` (all in FAULT, no firing board).

**Master election (§6).** Every node computes from the link-state database (own row + every node's row from
HELLO/LSA, both directions): link cost ETX = 1/(DR(a→b) × DR(b→a)) (×100, integer; a direction below 0.1 =
no link), path cost with ≤ 3 hops (≤ 2 relays, hop-limited Bellman-Ford), **score = worst-case path ETX to all
alive nodes** × 1.5 for FAULT × 1.5 for a low battery (resting VSYS 2.0–4.6 V; a node without VSYS is not
"low"); ties: mean path ETX, then the lower number. With every node in FAULT the order does not change, so
there is always a master. A **claim** = (epoch, score, number), fixed when made; the better claim has the
higher epoch, then the lower score, then the lower number — a total order, so every node ends on the same
claim. Every HELLO carries the claim the node follows and the **age of its evidence** that this master is
alive (the master's own HELLO = 0 ms; a neighbour adds its age): liveness spreads over the mesh like a time
stamp and never gets fresher on the way, so a node 2 hops from the master sees it alive without a direct
link. Rules:
- **Boot:** listen 2 s; follow any claim heard.
- **Master lost** (no evidence for 1.5 s): the alive nodes are ranked by score; rank 1 claims at once with epoch
  = highest seen + 1, rank 2 after 0.5 s if no claim came, …; conflicts resolve by the claim order above. A
  node that **hears nobody** (no HELLO for 750 ms: its receiver, or every other node is gone) claims only as a
  fleet of one with **epoch 0**, so it never out-votes a connected fleet that still hears it (measured: a
  deaf node became "alone: master of itself (epoch 0)", the fleet kept its master, the node followed it again
  when it heard again). A claim is adopted only from a master this node can reach over two-way links.
- **Takeover:** only the master decides, from its own view: a challenger that reaches every alive node with a
  score ≤ 0.8 × the master's (≥ 25 % better quality) for **20 s** continuously gets an explicit **HANDOVER**
  (flooded 3×, epoch + 1, the old master's boot epoch + fleet time against replays). The views of the other
  nodes may differ (asymmetric links): `/api/mesh` on a member can show a better node without a takeover.
- **Live lock:** no takeover while this node or any alive node is armed, arming, waiting for its BOOT press,
  running a sequence or holds a loaded cue list that has not run yet (`safety_live_flags()`, in HELLO/LSA);
  an established master (epoch > 0, older than 10 s) is not replaced by a better claim of the same or a lower epoch
  while live. A higher-epoch claim (re-election after a loss), a master of one (epoch 0) and a master hearing a better
  claim of its own epoch always give way, so a split fleet joins again while armed. A node that has had no fleet time
  base since boot never claims while the fleet is live; without a master a node holds its last fleet offset. **Master lost while live → the node stays armed** (field policy, owner 2026-12-08): it logs an ALARM and
  `ANOMALY: master lost while live (kept armed)`, running or pending cue lists go on on the last fleet offset (a
  pending start without sync records an ANOMALY and starts anyway), and an armed node may claim / follow a new master.
  STOP, the arm timeout and the node's own web page still apply.
- `/api/mesh` → `master`, `epoch`, `election` {state, claim, why, liveLock, challenger + for how long, lost,
  changes, `reason` ("#3: best worst-case link 0.91 to 4 present nodes; #1 would be 0.87"; "master
  (hysteresis)" when another one is better but not by 25 %; "live lock"), `scores[]` {q = 1/score, worst/mean
  ETX, penalty, reach}, `routes[]`}; `nodes[]` has every node's master/claim epoch/evidence age/score (one
  query shows whether all nodes agree).

Measured: after each fleet reboot (7 fleet updates), each forced master loss (HELLO pause of the master,
`meshctl … hello=0`) and each takeover, all 4 nodes followed the same master + epoch (the `nodes[]` views of two
USB nodes checked 2 s apart); master loss → new master 1.6–2.1 s after the master went silent; takeover
forced with `meshdrop` (60 % of the master's frames from two nodes dropped): handover 24 s after the drop began
(DR settles in ~4 s, then 20 s); live lock: a cue list loaded remotely on #5 blocked a takeover to a node 86 %
better for > 40 s ("live lock" in the reason), `seq clear` → handover 20 s later. The "master lost while live"
path could not be exercised (no node can arm in FAULT).

**Routing + relay (§5).** Every node computes next hops from the same matrix (≤ 2 relays). `ROUTE` frames carry
origin, final destination, hop count, kind; `dst` in the header = next hop. Reliable kinds (STATUS, CMD, ACK,
RESULT, key ACK) go as ESP-NOW **unicast** to the next hop's AP MAC (MAC acks + retries; the neighbour becomes
an ESP-NOW peer, 802.11b 1 Mbit/s); PING/PONG go broadcast (no retries: a retry would spoil the time stamps).
End-to-end retries: the asking node repeats a command to the master every 400 ms (4×) until the master
accepts; the master repeats it to every target every 300 ms (4×) until its ACK. Measured with the #3–#5 link cut
by `meshdrop` both ways: #5 → #3 via #1 (2 hops, ETX 2.16), commands, STATUS and 2-way pings relayed (RTT
4.8 ms over the relay vs 0.3–0.4 ms direct).

**Fleet time, 2-way (§7).** Every 2 s each member pings the master (routed): t1 = its send callback, t2 = the
master's receive callback, t3 = the send callback of the PONG (sent in a follow-up frame), t4 = the member's
receive callback; offset θ = ((t2 − t1) + (t3 − t4)) / 2, RTT = (t4 − t1) − (t3 − t2) (the callback latencies
cancel). The crystals differ by 13–31 ppm (measured), so a plain median of 16 s of samples lagged by
100–200 µs: the offset is a **least-squares line** (offset over local time) through the last 8 samples whose
RTT is ≤ 1.5 × the median, evaluated now. `/api/mesh` → `time` {synced, twoWay, skewPpm, offsetUs, offset1Us
(one-way), offset2Us, rttUs, residualUs (median of sample − clock in use), samples}. Measured (4 nodes, direct
links): residual median −24 … +32 µs on all members; member vs member on common radio events (`syncLog` of #1
and #5): medians −57 … +144 µs, extremes −225 / +275 µs (< 1 ms target); RTT 290–410 µs. The LED grid uses the
same clock.

**STOP flood (§7).** STOP from the web (`POST /api/stop`, no session needed) or USB (`stop`) raises the local
flag at once and wakes the mesh task, which floods `STOP` (origin, flood id, origin fleet time); every node
raises `safety_stop("mesh STOP from #n")` on the first copy, then rebroadcasts it (3 copies), de-duplicated
by (origin, flood id; ids start at a random value every boot). STOP is never dropped by the drop test, is taken
(and passed on) under the previous fleet key too and pre-empts the relay queue. `/api/mesh` → `lastStop`
{origin, hops, rxLatUs (flag raised here vs raised at the origin, fleet time), doneLatUs (handled by the
safety task)}; `/api/fleet` → `stopLatUs` per node. Measured: USB STOP on #1 → flag on #3/#4/#5 after
2.1–2.5 ms, handled 3.5–3.8 ms; web STOP on #4 → 1.8–1.9 ms / 2.5–2.8 ms on the 3 others (0.6 ms on #4 itself).

**Remote commands (§7).** `POST /api/cmd node=<1-99|all>&cmd=<command>` on any node (session + CSRF) → the
master → the target(s), which post `@web <command>` into their own safety task (the same rights as the web UI
there). Allowed: `arm`, `stop`, `disarm`, `scan`, `selftest`, `batt`, `fire <0-23>`, `seq start`, `seq clear`,
`name <x>`, `pulse <ms>`, `override <ch> on|off`; `cmd=seqload&cues=<text>` loads a cue list (≤ 30 cues, one
node). `all` = the master + every alive node (fleet arm = `node=all&cmd=arm`: each node runs its own pre-arm
checks and waits for its BOOT press). Freshness at the target: the master names the target's boot epoch and its
fleet time (refused if the target rebooted since, is not synced or the command is > 3 s old; `stop`/`disarm`
never refused). Answer `{rid}`; `GET /api/cmd` (or USB `cmd <n|all> <command>` + `cmdres`) lists per node:
accepted by the master → posted / busy / stale / invalid / no route → **done** with the events the command
produced (e.g. `web "arm" refused: FAULT latched`, `battery test: rest 0.11 V, …`, `cue list loaded: 2 cue(s)
(from #3)`); no answer within 30 s is reported. Web refusals are events now (they were USB-log only). In FAULT
the safety task now also runs `name` and `seq clear/show` (harmless; a loaded cue list holds the live lock).
Measured: `batt`, `scan`, `arm` (refused: FAULT), `name`, `selftest` (all 4 nodes: refused: FAULT),
`seqload` / `seq clear` from #3 to #5 via master #4, `cmd 3 batt` from #5 over a relay.

**BOOT confirmation from any node (§7).** While any alive node reports an arm request waiting for BOOT, every
node watches its own BOOT button with the same rules as the local press (debounce 20 ms, released ≥ 100 ms
before, 50 ms … 3 s, taken on release) and floods a `PRESS` with its fleet time; a node accepts it only if it
is synced and the press is −0.2 … +1 s old, and the safety task counts it only for an arm request that is
pending and was made before the press. **Not testable without a firing board** (arming is refused in FAULT).

**Fleet record (§8/§9).** Every member sends `STATUS` (state, live flags, faults, resting VSYS, temperature,
channels ok/plugged, clock residual + RTT, last STOP latency, config/key version, name, fault text, build) to
the master every second (routed, reliable); the master floods `FLEET` (10 nodes per frame + session clock) every
second and one `FLEET_TXT` (name, fault, build) per second. **`GET /api/fleet` on any node** (USB `fleet`):
master, epoch, reason, config/key version, and per roster number: name/id, status present/missing/never,
last seen, role, state, live flags, VSYS, temperature, faults, fault text, build, channels, clock (synced,
residual, RTT), STOP latency, config/build/key mismatch, link summary from the local matrix (links, best and
weakest quality, weakest RSSI, route, path quality, score); `alarms[]`: no master, master changed (60 s),
node missing, FAULT, battery low, clock (not synced or > 5 ms off), config / firmware / key mismatch, no route
(within 2 relays), weak link (quality < 0.6 or RSSI < −85 dBm), node key conflict.

**Fleet-wide web sessions.** Stateless tokens (cookie `sid`, 33 bytes hex): version | era | expiry (fleet
seconds) | 8 random bytes | HMAC-SHA256(K_tok, those fields | password version | key version)[0..16],
`K_tok = HKDF-SHA256(fleet secret, "ofw-tok-v1")`, compared in constant time; CSRF = HMAC(K_tok, "csrf" |
random): the same on every node. The **session clock** (era + seconds) is made by the first master and carried
in the FLEET record (kept across master changes; a whole-fleet restart = a new era = log in again; a member
answers 503 "no fleet clock yet" to a login until its first FLEET record, ~2–4 s after boot). 30 min sliding
(re-issued when > 5 min used). A password change anywhere (replicated) or a key rotation ends every session
fleet-wide; logout ends it on that node (other nodes accept the token until it expires — open point).
Measured: login on #4, the same cookie + CSRF on #1: `GET /api/fleet` 200, `POST /api/cmd` 202; after a key
rotation the old cookie → 401.

**Node keys and fleet key rotation.** Every node has a long-term X25519 node key (NVS `nodekey`; a node joined by
this firmware keeps its join key, whose fingerprint was the join code; the 4 test nodes made theirs at the first
phase-4 boot) and announces it (`NODEKEY`); the others **pin** the first key seen per active roster number (NVS
`nkpin`; a different key later = ALARM, ignored; no pins for numbers not in the roster); the master pins a new
node's join key at the join. **Removing a node rotates the fleet key** automatically (also `POST /api/rekey` /
USB `rekey` on the master): new random secret, version + 1, wrapped for every remaining member with
`HKDF(X25519(master node key, member node key), fleet id | version | target | master | random nonce)` +
AES-GCM — the removed node cannot unwrap it although it can still read the frames — stored (NVS `fkey` =
version + secret in one blob, previous key `ksold`) and switched at a common fleet time 8 s later (a local
deadline ≤ 15 s; a node armed at that moment switches in RAM and stores the key after disarm). The header
`flags` names the key version. Under the previous key only STOP and REKEY are taken (a removed node can send
nothing else); after a 3 s grace any other frame under it is a member that missed the rotation: any node
sends it the current secret again (wrapped for its pinned key, sealed with the old key). No config is adopted
while a rotation runs. Sessions end (K_tok changes). Measured: rotation v1 and v2 with #5 deaf (`meshdrop
100`) during the switch: #1/#3/#4 confirmed in 0.5 s and switched after 8.0 s; #5 got the key when it heard
again and switched at once; v3 on removing #5: #1 and #4 confirmed, #5 factory-reset itself and was re-joined
(no USB) as **#6** with key v3.

**Replay after a reboot of this node.** The sender side never repeats a nonce (boot epoch per boot, phase 2:
this is the "send counter high-water mark", 2^32 frames per boot). On the receiver, the highest boot epoch
seen per sender is kept in NVS (`rxep`, written only when a sender rebooted; raised only from HELLOs whose new
epoch was stable for 10 s, by ≤ 100000), and frames of an older boot are refused after a reboot. Within the
sender's current boot, frames recorded before this node rebooted could pass its new replay window: commands
are bound to the target's boot epoch + fleet time, a HANDOVER to the old master's boot epoch + fleet time, a
PRESS to fleet time; HELLO/LSA/STATUS replays only repeat old link data for a few seconds.

**JOIN_REQ flood.** New candidates per node limited by a token bucket (burst 8, 4/s), one update per candidate
per 300 ms, candidate table 8 entries LRU (the one being joined is never evicted). Not tested (no flooder).

**Overhead and heap (4 nodes, phase 4).** 11.3–12.5 frames/s sent and 27–32 received per node, own airtime
≈ 1.3–1.4 %, mesh CPU 2.6–3.3 % (phase 3: 6.3–7.5 frames/s, 0.7 %, 1.5 %). Static RAM −3.6 kB vs phase 3
(request buffers of the web server are on the heap only while a request needs them: cue upload 8 kB, OTA 4 kB,
`/api/cmd` 2.3 kB, setup 1 kB; JSON snapshots copy only the used node entries). **Free heap during an HTTPS
session (`/api/diag` over the session): 36.1–36.6 kB on all 4 nodes** (phase 3: 34–38 kB); idle (no TLS)
82–85 kB; lowest since boot 21–28 kB (21 kB: the master during a join + key rotation with a session open; the
phase-3 build showed 13 kB on #1). Mesh task stack 8 kB, ~2.9 kB unused. Fleet update with the phase-4 traffic:
36–154 s for 1.38 MB (2–4 passes, link dependent; phase 3: 38–100 s); in one run node #6 (weak link to the
origin #4 for the 1068-byte frames) got no chunk and was left out (it kept its firmware and was updated with a
single web update) — fleet update data is not relayed.

**Test controls.** `POST /api/meshctl rxdrop=<0-100>[&rxmask=<hex: bit n = from #n>][&revert=<s>][&node=<n>]`
(USB `meshdrop <pct> <maskhex> <revert_s> [node]`): drop that percentage of received fleet frames (never fleet
update data or STOP), RAM only, reverts (default 5 min) — used to force takeovers and relays.

## Fleet phase 5: fleet web UI, live push, alarms, black box, TLS buffers on demand, update repair

Design: `docs/FLEET_DESIGN.md` §8, §9, §9a; decisions and all numbers in §12c. Code: `webui.h` (page source
`webui_src/webui_fleet.html`, written into `webui.h` by `firmware/tools/gen_webui.py`), `net.cpp`
(WebSocket, push, new API), `tlsdyn.cpp` (TLS record buffers), `bb.cpp` (black box), `mesh.cpp` (section
"phase 5": alarm tracker, extended fleet record, black box over the mesh, update repair). Tested 2026-11-29 on the 4
C3 SuperMini of `nodes-31C9` (all FAULT, no firing board).

**One UI on every node.** Join the fleet WiFi, open `https://192.168.4.1/`, sign in once (one password for the
fleet; the session is valid on every node). Pages: **Fleet** (a tile per number: present / missing with "gone for" /
never seen / removed, MASTER, state, battery, temperature, channels ok / plugged, live flags, clock, build with a
mismatch mark, link bar = weakest link; tap a tile for the node: details, ARM / disarm / self-test / continuity /
battery / clear cues, hold-to-fire a jack, rename, all as remote commands through the master; fleet buttons: ARM
fleet, self-test / continuity / battery all, disarm all, command results), **Mesh** (graph: every directed link with
its delivery ratio, green ≥ 0.9 / yellow ≥ 0.6 / red; gold ring = master; election: reason, epoch, last decision,
live lock, challenger, scores; clock offset + RTT + last STOP latency per node; link table both directions),
**Show** (cue list across nodes `node jack seconds`, ≤ 30 cues per node, Load / ARM fleet / Start / Clear / Disarm
all), **Alarms** (active with acknowledge, history of this node, sound + vibration switch, test), **Black box**
(collect all nodes into one timeline, filter by node / kind, download JSON / CSV), **This node** (the former
single-node page: 24-channel grid with hold-to-fire and overrides, sequence, self-test, battery, device, events),
**Settings** (add a node with the join code, fleet firmware update with progress per node and repair of nodes left
out, names, remove a node, rotate the fleet key, admin password, pulse, birth time, certificate, logout, factory
reset hint). STOP is the fixed bar at the bottom of every page (works without a session; sent over the open
WebSocket and as `POST /api/stop`). A red banner on every page shows unacknowledged alarms (Mute / View /
Ack all); a new alarm beeps three times and vibrates once (sound off by default unless the page is served over
HTTPS by a node). Preview without boards: `python3 firmware/ui_preview/mock_server.py 8022 FLEET` (simulated
fleet incl. WebSocket and black box; `.claude/launch.json` entry `fw-ui-mock-fleet`).

**Live push.** `GET /api/wsticket` (session) → `{ticket}` (one use, 20 s); open `wss://<host>/ws`, send
`t <ticket>` as the first frame. The node then pushes the fleet record (same JSON as `GET /api/fleet` + `web`:
WebSocket clients, heap, AP clients) every 0.8–1.05 s and at once when presence, states, flags, faults, master or
alarms change. The client sends `p` every 5 s (keep-alive) and `s` = STOP. A WebSocket without a valid ticket is
closed after 5 s; the session token is checked before every push (an expired / logged-out / revoked session gets
`{"t":"auth"}` and is closed). Up to 4 WebSocket clients per node (12h: was 6; a 5th gets "busy, retry"), 8 sockets; request connections idle for 5 s are
closed. The page polls `/api/fleet` every second while the WebSocket is down.

**API (new / changed).** `GET /api/session` (CSRF token, this node), `GET /api/wsticket`, `GET /ws`, `GET /api/fleet`
(+ removed roster numbers, `links` = every directed link `[from, to, delivery %, RSSI at to]`, `scores`, `why`,
`masterForS`, `liveLock`, `challenger`, `alarms` with id / since / acknowledged, `alarmLog`, `ota`, `web`),
`POST /api/alarms/ack id=<id>|0`, `GET /api/bb?node=<n>&from=<seq>` (202 `{"pending":1}` while a page of another
node comes over the mesh: ask again), `POST /api/join` now **requires** `code=` (the join code on the new node's
setup page; checked against the candidate's key), `POST /api/ota` with `X-Fleet: 1` and `X-Fleet-Target: <n>`
[`X-Fleet-Via: <m>`] (repair: only that node, optionally through relay m, a present neighbour on this build).
`/api/diag` + `tls` (sessions, record-buffer statistics, refusals), `ws` (pushes, bytes, longest build, drops),
`allocFailed`, `bb`.

**TLS record buffers on demand (`tlsdyn.cpp`).** See design §12c: handshake 6 kB in / 4.5 kB out, idle sessions
without buffers, reads sized from the peeked record header, writes sized per record, a read guard in the transport
so no client can write past a smaller buffer, new sessions refused below 40 kB free heap. Free heap during an HTTPS
session 61 kB (phase 4: 36 kB); an idle session ~5.5 kB instead of ~45 kB.

**Black box.** Partition `blackbox`, ring of ≤ 112-byte records with seq, uptime and fleet time: boot (reset
reason, build, slot), every event, pulses (jack, result, ms, VSYS before → minimum = sag, source, end reason),
STOP with origin, continuity (scan / at arming / after disarm), links + clock + battery + temperature every 60 s,
master changes, alarms, fleet era. Written through a 4 kB RAM ring in RTC memory; flash only while no node of the
fleet is live and this node is not armed / arming / waiting for BOOT (≤ 8 records per flush). `/api/diag` → `bb`
(first / last seq, sectors, pending bytes, dropped, flushes, erases, errors, flush time, records recovered at
boot).

**Firmware confirmation.** Unchanged rule (mesh ran 30 s → confirmed). An upload to a node in the first 30 s after
its own update is refused with `ota begin` (image not confirmed yet).

**Measured** (details §12c): 4 WebSocket clients + a polling client per node: 1.00–1.10 pushes/s, 4.9–5.3 kB each;
alarm "node missing" in the browser 3.9–6.9 s after the node fell silent; black box 105–113 records/s from other
nodes over the mesh, 487/s from the own node; fleet update 34–37 s, repair 38 s direct / 37 s + 45 s via a relay.
Under heavy connection churn the free heap dips to ~5 kB for moments (open point, §12c).

Test helpers: `build/fleet_p5/` (`ws.sh` + `wsclient.py`: N WebSocket clients + poller via the Pi; `bb.sh` +
`bbcollect.py`; `diag.sh`; `fota1.sh` single web update; `ffota.sh` fleet update; `tota.sh` + `pi_target_ota.sh`
repair of one node; `devices.txt`).

## Fleet phase 6a: key catch-up, WiFi + certificate rotation on removal, heap churn

Design and all numbers: `docs/FLEET_DESIGN.md` §12d. Code: `mesh.cpp` (sections "phase 6a"), `identity.cpp` (access record
`facc`, key entitlement `fkent`), `net.cpp` (`/api/remove`, `/api/rekey`, `/api/rotation`, derived certificate, WebSocket
requests, heap gates), `tlsdyn.cpp` (admission, smaller handshake buffers, session tickets). Page source:
`webui_src/webui_fleet.html` (`firmware/tools/gen_webui.py` writes it into `webui.h`). Tested 2026-11-29 on the 4 C3
SuperMini of `nodes-31C9`.

**Removing a node** (Settings → Remove, admin password to confirm) rotates the fleet key, the **fleet WiFi password** and
the **fleet TLS certificate**. The page shows the new WiFi password and a QR code a few seconds later; ~13 s after the
request every node restarts once with them. Then every phone / PC: join the fleet WiFi again with the new password, open
`https://192.168.4.1/`, accept the new certificate once, sign in (same admin password); remove the old saved WiFi
password and any exception for the old certificate. "Also change the admin password" makes the page ask for it after
the restart (over the new certificate). "Rotate fleet key" has the same option ("with WiFi password + certificate",
default on). USB `wifi` on a node prints the current password.

**A node that was off** while the key rotated (also several times, also with a newer fleet firmware) catches up by
itself when it is back: it asks a member for the current key (`KEY_REQ` / `KEY_RESP`, authenticated with the node keys
pinned at the join), takes it only when two members agree (or only one member is around), restarts once with the new
WiFi password + certificate and keeps its number. A removed number gets nothing. A node on an older build then shows
"firmware mismatch": update it with "Update this node" (repair path). A rotation is refused while a present member runs
another build ("update first").

**API.** `POST /api/remove num=<n>&pw=<admin password>[&claim=<32 hex>][&t=<ms>]`, `POST /api/rekey pw=..[&access=1][&claim=..][&t=..]`
(master), `POST /api/rotation claim=<32 hex>` (no session) → `{ready, ssid, pass, qr, aid, restartInMs}` once the node
has the new access record. `/api/mesh` → `rekey` + `aid`, `aidApplied`, `accDay`, `restartInMs`, `entKv/entOk/entMembers/
entFrom` (key entitlement), `kqSingle`, `kqConflicts`, `catchup` {active, kvSeen, tries, asked, lastFrom, lastKv, reqTx,
reqRx, reqBad, reqRemoved, reqLimited, noPin, respTx, respRx, respBad}. WebSocket: `r <id> <GET|POST> <path>\n<body>` →
`{"t":"r","id","s","b"}` for `/api/cmd` (GET + POST), `/api/alarms/ack`, `/api/fire`, `/api/override`, `/api/arm|scan|
selftest|seqstart|seqclear|batt` (the page uses it for commands: no new TLS connection; a request without an answer is
never sent again over HTTP). Pushes come in 1.4 kB fragments; most are "lite" (no `alarmLog`; full every 10 s, on a
change and for a new client). Big answers are chunked; below a heap gate they get `503` + `Retry-After: 1` (the page
retries once). `/api/diag` `tls` + `refusedCount, hsUseMax, hsMsMax, admitFree, tickets, resumed, ticketBad, hsUseLast,
hsLowMin, heapLow {other, request, push, wsFrame, handshake, connSetup}` (lowest free heap since boot per activity),
`ownFreed(Bytes)`, `accDeriveMs`; `ws` + `rpc, owed, pushDepth, lite, low503`.

**Measured:** catch-up 0.57 s after the first request, back as the same number after the restart; with a newer fleet
build caught up + repaired in 37 s; the removed node's ≥ 41 requests all refused; deterministic certificate identical on
all 4 nodes, old WiFi password refused; churn test (4 WebSockets + a new TLS connection every 2 s) min free heap 27.8 kB
(phase 5: ~5 kB), 4 clients at 0.98–1.05 pushes/s.

## Fleet phase 6b: automatic fleet channel, phone hotspot, honest fleet update result

Design and all numbers: `docs/FLEET_DESIGN.md` §12e. Code: `mesh.cpp` (section "phase 6b": channel record, scans,
coordinated switch, search, hotspot station; fleet update result `FotaLast`), `wifiman.cpp` (AP channel, scans straight
on the IDF, station, mDNS `nodes.local`), `net.cpp` (boot channel, `/api/hotspot`, `/api/channel`), `identity.cpp`
(`fchan`, `id_hotspot_set`, `fotalast`/`planned` records). Tested 2026-11-29 on the 4 C3 SuperMini of `nodes-31C9`.

**Web page source.** `webui_src/webui_fleet.html` is the page; `firmware/tools/gen_webui.py` writes it into `webui.h`
(`build.sh` runs it first, so a build is reproducible from the repo). Edit the `.html`, never `webui.h`'s `WEBUI_HTML`.
Since 2026-12-30 the generator also writes the page as served: `WEBUI_GZ` (gzip level 9, ~34 kB instead of ~96 kB),
`WEBUI_CSP` (the SHA-256 of its one `<style>` and one `<script>` block, so the bytes never change per request) and
`WEBUI_ETAG`. `GET /` sends it with `Content-Encoding: gzip` in 1.4 kB pieces, `Cache-Control: no-cache` and the
ETag; a browser that has it gets `304` with no body. Measured on board 1: the lowest free heap while the page is
sent rose from 23.5 kB to 31.5 kB, a load takes a third of the airtime. The page signs in by itself when no admin
password is set (any 401 tries an empty password once, see "Setup").
Preview with mock data: `python3 firmware/ui_preview/mock_server.py`.

**Fleet channel.** The fleet is no longer fixed on channel 1. The master evaluates the channel 30 s after it became
master, 20 s after a join, after the mesh delivery stayed below 0.8 (median of all links) for 60 s (at most every 15 min)
and on **Mesh → Re-evaluate channel**: every node scans 1 / 6 / 11 (and the channel in use) at the same fleet time,
~0.1 s per channel with 0.4 s back on the fleet channel in between, and reports the foreign WiFi it heard (count + summed
power, overlapping channels weighted). The fleet moves only when the best channel is ≥ 6 dB quieter for the **worst**
node and the current one is louder than −85 dBm; **never while live** (armed / arming / show loaded: no scan, no switch;
a pending switch is dropped). A switch = "channel c at fleet time T" (3 s ahead, record repeated every 0.3 s): every node
changes its AP + ESP-NOW channel at T (measured: all nodes within 0.12 ms); phones / PCs on the APs are disconnected
once (the AP restarts on the new channel) and reconnect. **Mesh → Move the fleet to channel** does it by hand.

**Finding the fleet.** At power-on a node scans its stored channel (~0.12 s); if no AP of its fleet is there, every other
channel (~1.8 s) and starts on the one with the most fleet APs (a planned restart — fleet update, rotation — skips the
scan). A running node that hears no member (missed a switch) or a master whose part of the fleet misses members scans
the other channels for its fleet SSID (after 8 s alone / 20 s as a part, then 30 s … 5 min) and moves there; of two parts
the one with the lowest node number stays. An unconfigured node puts its setup AP and join beacons on the channel of the
nearest `nodes-*` fleet (also later, while no phone is on its setup AP). Old builds (before 6b) cannot search: the master
refuses a channel change while a member's last known build differs.

**Phone hotspot / external WiFi** (Settings → Phone hotspot, or on the setup page): only the master joins it as a station;
the fleet first moves to the hotspot's channel (coordinated switch, never while live), the fleet WiFi stays on. On the
hotspot the master answers `https://nodes.local/` and `https://node-XXXX.local/` (mDNS); the page stores the hotspot
address in the browser and offers it (Settings, login screen). A new master takes the hotspot over (directly on the known
channel, ~10 s). Hotspot gone: the fleet keeps running on its own WiFi, the master retries (5 s … 2 min, never while live),
alarm "hotspot lost" after 30 s. Addresses in 192.168.4.x (the fleet AP's range) are refused. The password is never shown
again (only the SSID).

**Fleet update result.** A whole-fleet update now reports every member that was not updated and why ("no answer",
"incomplete", "error: …", "not present at the start", after the reboot also "ready, but missed the switch"); with no member
ready nothing switches. The result is kept in NVS (`fotalast`) over the common reboot; the origin node shows it
(`otaLast` in `/api/fleet` + `/api/ota/status`), raises "update incomplete" per node, and Settings lists those nodes with
**Update this node** (repair path) until they run the new build.

**API.** `POST /api/hotspot ssid=<1..32>&pass=<"" or 8..63>` | `clear=1`; `POST /api/channel` (re-evaluate) |
`ch=<1..13>` (move). `/api/fleet` + `/api/mesh` → `radio` {ch, cv, why, next, inMs, switches, lastSwitchAgoS,
lastSwitchLateUs, eval {active, res, trigger, wCur, wNew, ageS, quiet, margin, chans}, scan [[node, delivery %, APs ch1,
dBm ch1, …]], search {runs, moves, foundCh, foundN}, hs {set, ssid, state, byMaster, ip, ch, rssi, ups, losses, upS}};
`otaLast` {session, ready, committed, chunks, failed [{num, why, err, have}]}. Mesh frames: `T_CHAN` 0x0D (master's
channel record, flood), `T_CHSCAN` 0x0E (scan request, flood), routed `K_CHREP` / `K_CHEVAL`; all older frames unchanged.

**Measured** (§12e): switch skew ≤ 0.12 ms, no node lost; Pi (NetworkManager) back on the AP 15.9 s after a switch; deaf
node back 12.8 s after the switch; returning node on the moved fleet 2.2 s after boot; join on channel 11; hotspot:
fleet moved + master connected 1.3 s after the switch, master change 9.8 s, `nodes.local` from the Pi; STOP 2.6–3.4 ms
with the station (2.7–4.2 ms without), clock residual within ±60 µs; free heap 55 kB (min 38 kB) with HTTPS + station.

## Fleet phase 7: status LED scheme, fleet-synchronous show start

Design notes, decisions and all numbers: docs/FLEET_DESIGN.md section 12f. LED meanings: "LED colour code" below.

* **Status LEDs.** `ledpat.h` holds the pattern table (X-macro) and `led_codes()`, the one function that decides what the two
  head LEDs show. The safety task renders it (`led_status`, every 10 ms on the fleet 10 ms grid, a frame only on change) and
  publishes the codes; the mesh task supplies the fleet part (setup / alone / master / weak / update / synced / client /
  number) as one lock-free word every 250 ms. `/api/fleet` nodes carry `led: {h0, h1, f}`; the Fleet page draws two dots per
  tile from them with the same table (generated into the page by `firmware/tools/gen_webui.py` at `@@LEDPAT@@`; check:
  `build/fleet_p7/ledtest/cmp_mirror.sh`). Tile button **identify** / sheet button **Identify** = remote command
  `identify` (10 s white blink of all LEDs + the module LED; handled in the target's mesh task).
* **Fleet Start** (Show page): the master turns a fleet-wide `seq start` into `seq start @T` (T = its fleet time + 1.5 s);
  every node checks armed / list loaded / synced / T 20 ms .. 10 s ahead / arm time left, and runs its list on the fleet
  clock from T. `/api/fleet` nodes carry `show: {st, firstLateUs, maxLateUs}` (st: scheduled, running, done, not started,
  stopped, no cue list; lateness clamped to ±32.767 ms in the fleet record); the Show page lists it. STOP ends a waiting or
  running list at once. The local Start on "This node" (`/api/seqstart`) still starts at once (no fleet time).
* **Bench only:** `bench simarm <s>` (USB or `cmd all bench simarm 120`) lets a list run without arming, cues only logged
  (`SIM cue n Jx at F <fleet s>, late <us>, gap <us>`), nothing driven; arming is refused while it is set or a list runs.
  Tools: `build/fleet_p7/showtest.sh` (N fleet starts through the Pi + per-node results), `showtest2.sh notready|stop|stoprun`,
  `st_analyze.py`.
* **Measured** (4 C3 SuperMini, bench build, 25 starts × 4 nodes × 5 cues): every cue 0–9 µs after its due time on the
  node's fleet clock; the fleet clocks agree within −126 … +233 µs (same HELLO received by #1 and #9), member residuals
  −36 … +97 µs: all nodes within 0.25 ms of each other and of T. Details and the edge cases: §12f.

## Fleet hardening (2026-11-29): STOP during the cue wait, black box recovery, soak, review fixes

Design notes and all numbers: docs/FLEET_DESIGN.md section 12g. Tools: `build/fleet_hard/` (see its `devices.txt`).

* **Cue wait sleeps.** A cue due within 3 ms is no longer waited for busy: the safety task blocks on a task notification
  until 250 µs before the due time (one-shot GPTimer interrupt, priority 3) and only that last part is busy, on the fleet
  clock as before. Meanwhile the WiFi, mesh and web tasks run, so a STOP is received and `safety_stop()` wakes the task at
  once (the cue is skipped). Without the timer (init failed) the wait stays busy. USB `seq log` shows `cue wait: … sleeps,
  timer wake late max … us, busy part max … us, cues late by a wake …`.
* **STOP handled at once.** After the flood went out (not before: a disarm waits for the rail), `safety_stop_kick()` wakes
  the safety task out of its 1-tick queue wait (web, WebSocket `s`, USB, mesh relay). A received STOP frame goes to the front
  of the mesh receive queue (a full queue drops its oldest frame for it).
* **Pulse gap sleeps too.** The ≥ 20 ms hold-up recharge gap between two pulses in `do_fire` is slept the same way (it was a
  busy loop of up to 20 ms at the highest priority); a STOP raised during the gap or the chain steps refuses the pulse.
* **Fleet update never live.** A fleet update is refused while any node is live (also when the upload is answered: "the
  fleet is live") and the origin aborts it if the fleet becomes live while it sends; arming is refused while this node
  sends or receives a fleet update.
* **WebSocket entries die with their socket.** The server's `close_fn` clears the socket's WebSocket client, ticket-pending
  and activity entries; a request over a WebSocket must also come from the TLS session that showed the ticket (a reused
  socket number never inherits another client's session).
* **TLS admission learns from the last 8 handshakes.** The handshake peak used for the admission (peak + 27 kB free) was the
  largest since boot: one outlier raised it to the 26 kB cap for good (53 kB needed; a node has ~50 kB free with one
  session), and the node refused nearly every new client (soak). Now the largest of the last 8 handshakes (≥ 18 kB).
* **Black box after a reset.** Records waiting in RTC memory survive a reset and are written to flash afterwards (tested:
  12 records waited, USB `reboot`, all 12 in flash with seq order intact, boot record `recovered: 12`). Records already in
  flash before the reset (tail not yet moved) are no longer written twice; ring walks are bounded by the ring size (was 200
  records).
* **Soak** (2 h 5 min, 4 nodes, bench build; details §12g): 0 resets, heap min 16.4 kB (node with the web clients) / 37–39 kB,
  24 fleet starts with every cue ≤ 3 µs late, STOP on the members 2.5–6.7 ms, clock residuals −30 … +50 µs, 2 forced
  master losses (new master ≤ 4 s), one channel re-evaluation (stay). Weak part: with 2 WebSocket clients that reconnect
  hard + a poller making a new TLS connection every 5 s, only 0.22 pushes/s per client (heap at the admission limit);
  2 clients that keep their socket: 0.92 pushes/s.

## Fleet web capacity (2026-11-29): 4 live clients per node, RAM recovered, push deltas

Design notes and all numbers: docs/FLEET_DESIGN.md section 12h. Tools and raw data: `build/fleet_web/` (see its `devices.txt`).

* **4 live screens per node, the 5th gets "busy, retry".** At most 4 WebSocket clients per node. When all 4 slots are taken,
  `GET /api/wsticket` answers 503 `{"error":"busy, retry","busy":1,"retryS":5}` (a ticket frame that finds no slot: a
  `{"t":"busy"}` frame, then the close). The page shows "This node already serves 4 live screens: retrying …", does not poll
  meanwhile and gets in at its next try once a client leaves. More screens: join the WiFi of another node (each node serves
  its own AP's clients). A client that sends nothing for 20 s loses its slot (the page sends `p` at least every 5 s). The
  page polls `/api/fleet` only without a socket or when an open one stays silent for 8 s; the node closes the request
  connection after the ticket answer (one TLS session less per connecting page).
* **Pushes as deltas.** The fleet record is built once per tick for all clients; a client that got the previous record gets
  only what changed (`{"t":"d","seq":n,"base":n-1,…}`, `wsdelta.cpp`, ~0.8 kB instead of ~6 kB for 4 nodes), one that missed a
  record the last two deltas, a new client (or every 30 min, or on its `f` request) the full record with `seq`. The page merges
  (`dApply`) into a copy of its state and asks for the full record when a delta does not fit. Host test of encoder + page merge:
  `build/fleet_web/deltatest/` (`gen.py` → `deltatest` → `node check.js`).
* **RAM.** Static RAM 101.5 → 87.6 kB (log ring 12 → 5 kB, `/api/status` snapshot and certificate buffers on the heap for
  their call only), task stacks −4 kB (console 8 → 7 kB, network events 4 → 3 kB, HTTPS server 10 → 8 kB), mesh receive queue
  20 → 12 frames. Free heap with one HTTPS session ~71–75 kB (was ~50 kB); one idle WebSocket client costs ~4.3 kB.
* **Console.** `mesh` / `fleet` / `cmdres` dumps go straight to USB (not through the log ring). Bench build: `tlstest` prints
  the console task's stack depth of the certificate generation / derivation (run at boot in that task).
* **Diagnostics.** `/api/diag`: `tasks` (every task: name, priority, stack never used), `bootHeap` (free heap at setup, after
  the identity, the safety task, WiFi, the AP, the TLS key, the HTTPS server, mDNS, the mesh), `heapTotal`; `ws` + `pushFull`,
  `delta`, `deltaBytes`, `deltaLenMax`, `twoDeltas`, `shapeChanges`, `replaced`, `askedFull`, `busy`, `silentDropped`,
  `buildGapMaxMs`, `depthFull`, `depthDelta`, `max`; `mesh.rxQueueMax`.
* **Alarm.** "master changed" is no longer raised while the master is being elected (it read "#0" and beeped once more).
* **Measured** (30-min runs, details and the before / after table in §12h): 4 clients on one node 0.999–1.000 pushes/s each
  (was 0.22/s with 2 clients in the soak), 3 more on a second node at the same time 0.999/s, the 5th "busy" every ~5.7 s and
  in 2 s after a client left; heap minimum 26.8 kB on the node with 4 + 1 clients (was 16.4 kB), 0 resets; STOP on the
  members median 3.6–4.0 ms / max 4.9 ms (was 4.0 / 7.5 ms), cues 0–8 µs late, clock residuals −40 … +60 µs (−60 … +100 µs
  with web load). Host test of the delta encoder + page merge: `build/fleet_web/deltatest/run.sh`.

## Task stacks (2026-11-29): high-water marks over resets, "This node" without polling

Design notes and all numbers: docs/FLEET_DESIGN.md section 12i. Tools and raw data: `build/fleet_stack/` (see its `devices.txt`).

* **Stack record (`stacks.cpp`).** The lowest free stack per task on this build since power-on, kept in RTC memory over
  software, watchdog and panic resets (a new record at power-on or with another build; the previous build's record is kept
  once, so a fleet update's receive / send is still seen after the reboot). Sampled every 5 s by the console task (not while
  armed, arming or a list runs; at priority 1), at every `/api/diag` / USB `stacks` and before every planned reboot.
* **Where to read it.** `/api/diag`: `tasks` (now), `tasksWorst` (`boots`, `samples`, `list` [name, lowest]),
  `tasksPrevBuild` (`build`, `boots`, `list`), `stackSizes` (our tasks). USB `stacks` (all builds): per task priority, size,
  now and lowest, plus the previous build; `stacks clear` starts the record again.
* **Measured** (hotspot connect / loss / reconnect, channel switch, rekey, black box of all nodes, USB console dumps, removal
  with WiFi + certificate rotation, join, fleet update, the node page): worst free bytes console 2992 of 7168, safety 2824
  of 8192, mesh 2324 of 8192, HTTPS 3676 of 8192, network events 2020 of 3072, every IDF task ≥ 2064. All above the limits
  (1 kB; safety and mesh 2 kB): no stack changed.
* **"This node" page.** With the live socket open it asks every second over the socket for the compact status
  (`GET /api/nstat`, ~1.2 kB: state, voltages, arming, sequence, clients, channel tiles as arrays, `rev`) and fetches the
  full `/api/status` (~9 kB, also over the socket) only on entering the tab, after an action, every 60 s and when `rev`
  changes (settings, fault texts, self-test, battery, channel test results, a new event). Without a socket it polls
  `/api/status` every second as before. Measured on a node: 44 compact answers in 45 s, 1 full, no HTTP request, no 503.

## How firing is protected (r3 has no physical arm key)

Respin 3 has **no key switch**: both hardware barriers (FW_ARM → Q27 rail, FW_OE → gate 595 outputs)
are MCU pins. The protections are:
1. **SW1** (slide switch) is the physical master-off; with SW1 off nothing can fire.
2. **Arming** runs only in the safety task, only after a passed power-up self-test, and repeats the pre-arm
   checks every time: T0, T1, scan, T2/T5 (no-plug channels, one bit at a time), T3, OE_RB, resting
   VSYS ≥ 4.6 V, predicted fire current ≥ 1.2 A (loaded-battery test).
3. **Web arming needs a local action**: after "ARM" in the UI, the **BOOT button on the SuperMini** must be
   pressed (and released) within 30 s (head LED D49 flashes red/white). A request is refused while BOOT
   already reads pressed; the level is debounced (20 ms), the press counts only after ≥ 100 ms released and
   must last 50 ms … 3 s; an ignored press is logged with the reason; BOOT held > 10 s logs a warning (in the
   first 2 minutes after power-on it is the factory reset instead, see "First start"). USB `arm YES` needs no press (USB is physical
   access). **Default off since 2026-12-07** (owner: BOOT is not reachable in the closed enclosure, the admin
   login is enough); `armbutton on` (USB only) brings the BOOT confirmation back.
4. Per channel: only a channel that read **plug + continuity OK** at arming fires, once. A per-channel
   **override** (set while disarmed on a plugged channel, UI checkbox or `override <ch> on`) allows an open
   match or a refire; one override = one pulse; pulling the plug clears it.
5. **STOP** (UI header, always visible, works without login; USB `stop`) aborts a sequence, cancels a
   pending arm request, disarms and empties the command queue (an `arm`/`fire` queued before a STOP, or
   older than 2 s, is dropped). USB `stop`/`disarm` raise the flag at once, also during long commands. Auto-disarm after 30 min armed (bench build 2 min) and when a cue
   list is complete.
6. Every pulse is hardware-timed (RMT one-shot ≤ 15 ms, ≤ 8 ms below 5 V rest), with the §6 short abort.
   A short abort ends **that pulse only**; the node stays armed and a cue list continues.
7. **Field policy (owner, 2026-12-07): measure and record, do not disarm.** While armed, VSYS < 3.5 V,
   resting VSYS < 4.0 V, VFIRE < 80 % of VSYS and stopped ADC frames (restarted at once; disarmed only a console line
   unless it keeps stopping) are recorded as
   `ANOMALY (recorded, stays armed)` events (one per kind per 10 s) and in the black box; a fire command whose
   pre-checks fail (OE_RB/FW_OE, chain pattern) skips that pulse only. Every pulse is logged as
   `FIRE CH<n> J<n+1> <source>: <bridge|time|ABORT|ERROR> <ms>ms V<VSYS before>><min> F<VFIRE at 1.5 ms> pre <continuity
   class before> <pin V>` (plus a `J<n>: <reason>` line for refused, aborted or ADC-less pulses).
   Still disarming: STOP / `disarm`, auto-disarm (timeout, end of the cue list), OE_RB low while armed for
   > 1 ms (barrier 2 lost), the post-pulse chain readback / OE_RB check and a failed IDLE re-park (the next pulse
   could hit another channel), and a hardware fault during a pulse.

Residual risk: once armed, any valid web session can fire eligible channels until disarm/timeout;
whoever presses BOOT confirms whatever request is open; **USB is unauthenticated full control** (`arm YES`,
`armbutton off`, the USB-JTAG debug port) — keep laptops off the node during a show and burn DIS_USB_JTAG
for production. STOP and SW1 always win. A hard-wired arm key is the candidate for the next respin.

## Web UI
Fleet UI: see "Fleet phase 5" (pages, API, push). Preview without a board: `python3 firmware/ui_preview/mock_server.py
8022 FLEET` (and `8020 SAFE` / `8021 ARMED` for the "This node" page with mock `/api/status`); `node
firmware/ui_preview/shoot.mjs` (headless, all three mocks running) writes `ui_<page>_desktop.png` / `ui_<page>_phone.png`
(1100 / 400 px wide) into this folder for the pages fleet, mesh, show, alarms, log (black box, collected), set (settings),
node_safe and node_armed (the Fire page with J1, J2, J4 selected as a 1 s chain; armed: that plan loaded), and reports page errors. The mock has no hardware and no security — it only shows the layout.

The **Fire** page (first tab, this node; formerly "This node") keeps the rules of the former single-node page:
Served from flash, **mobile first for outdoor use at night or in the cold with gloves**:
touch targets ≥ 52 px, 17 px text, no double-tap zoom or long-press menu; **STOP** is a full-width bar at the
bottom of the screen (thumb reach), acts on touch-down and works without login; FIRE is press-and-hold (0.9 s until
the button is full; releasing early cancels), not a double tap; nothing is rebuilt under a finger that holds FIRE;
when the node has not answered for 3 s the FIRE / ARM area is hidden; "Sun" switches to a high-contrast light theme for
daylight (remembered on the phone); the screen is kept awake (Wake Lock) and FIRE/STOP vibrate where the phone supports
it. Layout, top to bottom:
- **Status card**: node name, state badge (SAFE / ARM? / ARMED / FAULT), VSYS; what is already fine as one green line
  (battery, self-test, e-matches) and **only what blocks arming** as a row with its fix button (battery too low / no
  battery voltage, self-test needed, no e-match with continuity); then the four steps *tap jacks › ARM › press BOOT ›
  hold FIRE* with the current one highlighted; buttons Continuity, Self-test, Battery.
- **Channels as on the node**: the 24 jacks in their PCB positions seen from the LED side (the board is turned over in
  the case, so KiCad x is mirrored; positions from `hw/openfireworks_v2.kicad_pcb`): left column J24 … J13, right column
  J12 … J1, top = the switch / USB edge; each tile shows its WS2812 LED **in the colour the LED has now** (the
  firmware reports the channel LED buffer as `led` in `/api/status` and `/api/nstat`, so the tile and the LED cannot
  disagree; colour code below), the jack number, the state (MATCH / OPEN / SHORT / no plug / not measured; armed: WILL
  FIRE) and the last pulse (result, length, how long ago). The two head LEDs D50 / D49 sit in the middle beside J22 /
  J10, animated by the same mirror as the Fleet tiles. **Tap a jack to select it**; the order of the taps is the firing
  order (number badge). "All green" selects every channel with an e-match (armed: every channel that will fire).
- **How to fire the selection**: *Together* (all cues at 0 s: the node still fires one pulse at a time, ≥ 20 ms
  apart, so about 25 ms between channels) or *Chain* with a delay in s or ms between consecutive channels.
- **Action card** (sticks above the STOP bar on a phone): the selection, then
  - SAFE: **ARM** (greyed until arming can pass). With two or more channels selected, ARM first loads the selection as
    the node's cue list (`POST /api/seq`, the existing sequence mechanism), then sends the arm request; with one or none
    it only arms. With the BOOT confirmation on, the card then shows "Press BOOT on the node now" with the countdown.
    A chain longer than the arm time (show 30 min, bench 2 min) is refused in the page.
  - ARMED, selection = the plan loaded at arming: **HOLD TO FIRE** starts it (`POST /api/seqstart`); the node fires
    the cues in time order and disarms when the list is done. One channel selected: **HOLD TO FIRE J<n>** fires it at
    once (`POST /api/fire`, as before; the node stays armed). Any other multi-channel selection: the plan is fixed at
    arming, the card says so and offers Disarm / "Select the plan".
  - While a list runs: cue i / n and the time; STOP aborts the rest.
  The page remembers the selection and the plan it loaded (browser storage, keyed to the node serial and uptime); a
  cue list loaded otherwise (Show page, text list) is reported with a Clear button.
- Folded away: **Channel details** (class, sense voltage, resistance estimate, last pulse, fault text, override checkbox
  while disarmed: an override fires an open match or refires once), **Cue list as text** (`<seconds> <jack 1-24>` per
  line; Load disarmed, Start armed; cues ≥ 20 ms apart in practice; a cue more than 2 s late is skipped and logged),
  **Battery**, **Self-test** (boot, T0, T1, scan, OE_RB, T2, T5, T4, T3, overall), **Device** (VSYS now/rest, VFIRE,
  V5_LED estimate, chip temperature, FW_ARM/FW_OE, OE readback, BOOT confirmation, pulse length, WiFi clients, uptime,
  watchdog, latched chain word, serial, firmware), **Events** (last 25, newest first).
- **Settings** tab, "This node" card (pulse ms, name, password change, birth time from the
  phone clock while unknown, certificate download, logout).

Setup mode (unconfigured): `GET /` setup page, `POST /api/setup` (no session; header `X-Setup: 1`; form
fields `password`, `password2`, optional `hsSsid`, `hsPass`; answers `{ok, ssid, pass, qr, nodeNum,
restartS}` and then reboots the node; 409 once configured), `GET /cert.pem`, `POST /api/stop`,
`POST /api/ota` (`X-OTA: 1`), `GET /api/diag` (`X-Diag: 1`); plain HTTP on
port 80 answers every path with one static link page (captive portal) and a DNS server answers every name
with 192.168.4.1. Nothing else is served there. Configured nodes keep both on the fleet AP (field test 2026-12-07): port 80 redirects every path to `https://<the address the request arrived on>/` (192.168.4.1 on the fleet AP, the station address on the hotspot), DNS answers every name with 192.168.4.1, so any typed address and the phone's own captive-portal check lead to the page.

API (all JSON, HTTPS only): `GET /api/status` (session; includes `ssid`, `node`, `nodeNum`, `rev`, `led` = the 24 channel LED colours as 6 hex digits each, raw levels before the current cap), `GET /api/nstat` (session; compact status incl. `led`, see "Task stacks"; both also over the WebSocket as `r <id> GET <path>`), `POST /api/login|logout|passwd|arm|scan|selftest|batt|fire|override|pulse|name|birthtime|seq|seqstart|seqclear`
(session + `X-CSRF-Token`), `POST /api/stop` (no session; flooded to every node of the fleet); mesh / fleet: `GET /api/mesh|candidates|diag`,
`POST /api/join|remove|meshctl`, see "Fleet mesh". The web server never touches hardware: it posts
`@web …` commands to the safety task (fewer rights than USB: no `mux`, `reboot`, `resetpw`, `armbutton`,
bench tests, no pulse length per fire).

Security: visible fleet SSID `nodes-XXXX` (no product name; a hidden SSID adds no security, design §11),
generated WPA2 password, HTTPS only for all data with a self-signed EC P-256 certificate (setup mode: per
device; configured: one fleet certificate on every member, see "Fleet mesh"), admin
password PBKDF2-HMAC-SHA256 (20 000 iterations, salted), stateless fleet-wide session token in a cookie
(HMAC under K_tok, HttpOnly, Secure, SameSite=Strict, 30 min sliding, see "Fleet phase 4"), CSRF token header
derived from it, escalating login lockout per node (2 s … 30 s),
CSP with a per-request nonce (no inline styles; the fleet page: SHA-256 hashes of its one style and one script
block instead, see "Web page source"), HSTS/nosniff/DENY/no-referrer/no-store (the fleet page: no-cache + ETag). Device certificate
with subjectAltName (IP 192.168.4.1, `node-XXXX.local`), serverAuth EKU, valid from the firmware build date for
~825 days (Apple limit). It is stored in NVS and survives `factoryreset`: to renew it, erase the flash and reflash (new
certificate, new identity). The fleet certificate (SAN IP 192.168.4.1, `nodes-XXXX.local`, `nodes.local`) is
removed by `factoryreset`. TCP keep-alive (5 s idle, 3 × 3 s) closes HTTPS sockets of vanished clients (a
stale TLS session holds ~45 kB of heap; without it the next handshake failed for lack of memory). PMF capable flag set, but deprecated in IDF 5.5 [verify]. First-boot secrets from the
hardware RNG (`bootloader_random_enable`), TLS key generated after the radio is up. WiFi TX power at
minimum while armed.

## LED colour code

Head 0 (D49) = safety, head 1 (D50) = fleet / radio. Both come from one function, `led_codes()` in `ledpat.h`; the node
reports the codes in the fleet record and every UI tile mirrors both heads with the same pattern table (generated into the
page by `firmware/tools/gen_webui.py`), so the mirror and the LEDs cannot disagree. Patterns differ by rhythm, not only by
colour. Details and measurements: docs/FLEET_DESIGN.md section 12f.

| LED | pattern | meaning |
|---|---|---|
| D49 (head 0) | blue, steady | booting |
| | green, steady | SAFE, self-test passed |
| | yellow, steady | SAFE, self-test failed / not run (arming refused) |
| | cyan-blue, steady | busy (test or command running) |
| | orange / green alternating, 1 Hz | SAFE, battery too low to arm (resting VSYS below 4.6 V) |
| | red / white, 8 Hz | web arm request: press BOOT now |
| | red bright / dim, 2 Hz | ARMED |
| | magenta blink, 2 Hz | FAULT (reset needed: SW1 off/on) |
| D49 + D50 | white blink, channels fill up white | BOOT held: factory reset countdown (all white = reset) |
| D50 (head 1) | green, steady | fleet member, good link to the master |
| | blue, steady | master |
| | yellow blink, 1 Hz | weak link (path to the master quality < 0.6 or first hop RSSI < -85 dBm) |
| | red blink, 4 Hz | alone: the fleet has other members, none heard (fleet not found) |
| | purple ramp, 2 Hz ("running") | firmware update (web upload or fleet update) |
| | white, slow pulse (3 s) | setup mode (not configured) |
| | white: long blinks, then short blinks | node number at power-up (tens long, ones short; USB `lednum` repeats it) |
| | + short white flash every 2 s | on the fleet clock: every synced node flashes at the same instant |
| | + second white flash at +250 ms | master |
| | + cyan double flash (+500 / +700 ms) | a phone / PC is connected to this node (AP station or web session) |
| all 26 LEDs | white blink, 250 ms / 250 ms, 10 s | identify (UI button on the node tile or in its sheet, any node, over the mesh; USB `identify`); head 0 alternates white with its safety colour; while live only head 1 blinks (and head 0 never while ARMED / arm request) |
| channel, disarmed | off | no plug |
| | green | plug + e-match continuity OK |
| | yellow/orange | plug, match open |
| | red | SHORT (CHn at GND: FET/TVS shorted or shorted plug) |
| | cyan | override set |
| | dim white | fired (plug still in; cleared when the plug is pulled) |
| | dim blue | not measured yet |
| | purple bar | firmware update progress (only when no channel has a plug, never armed / arming / live) |
| channel, armed | red | will fire (pink = via override) |
| | dim white | fired |
| | red blink | last pulse aborted / failed |
| | off | will not fire |

The heads are evaluated every 10 ms on the fleet 10 ms grid (synced nodes change together) and a frame is sent only when a
colour changed (or every 200 ms); no frame in the 5 ms before a due cue. Module LED (blue, GPIO8 of the SuperMini, not on our
board): fleet-clock flash pattern, see "Fleet mesh"; identify = 10 Hz flicker.

LED current is capped at 0.28 A (estimate with 20 mA per colour). `LED_CH_POPULATED` in `board.h` must
match the fitted channel LEDs (a bridged channel takes no slot in the chain).

## DMX / RDM (Art-Net, sACN), 2026-12-26

Contract: [docs/DMX_RDM_INTERFACE.md](../../docs/DMX_RDM_INTERFACE.md) (v0.2). The **fleet master** listens for
Art-Net 4 and sACN **unicast** (default universe Art-Net 100 / sACN 101), applies the safety rules per node (channel 1
in 153–204 **and** channel 2 = 90, held 1 s; fire J1…J24 on rising edges) and sends one fleet command per 40 ms with
every fired channel (`dmxfire <node>:<hex mask> …`). DMX never arms: the node must already be ARMED. It answers RDM
over Art-Net for every fleet node (UID 7FF0:<serial>, DEVICE_INFO, labels, start address, identify, 28 sensors,
PYRO_STATUS 0x8001). **Off by default:** `dmx on` (USB, or a fleet command to every node). Code: `dmx.cpp`. Test from a
PC: `python3 firmware/tools/dmx_test.py <node-ip>` (never arms; with `sudo` if luxdmx-link holds port 6454 on the PC). Tested on board 1 (bench build, SAFE,
2026-12-27): Art-Net poll/TOD/RDM, safety window + key, 1 s hold, short gap, broadcast ignored, edge → `dmxfire` →
"not armed" refusal; sACN unicast frames received. Not yet tested: firing while ARMED, several nodes, several senders.
**Memory (2026-12-29):** nothing exists while DMX is off; on, one 1.3 kB block (per node: rule state; per sender:
safety bits + ready bits, no frame copies). No own task and no queue: packets are handled in the AsyncUDP task (already
running for the captive DNS), the timers and fire commands in the console loop (`dmx_poll`). Before: ~13 kB with DMX
on, which kept the free heap under the 45 kB a new HTTPS connection needs (web UI unreachable). Measured on board 1:
57.5 kB free with DMX on (was 43.7 kB).
`dmx` (no arguments) also prints the reset counters, free heap and every node's address and safety state.

**Heap under load (2026-12-30).** Three changes, measured on board 1 with `firmware/tools/heap_load.sh` (two browsers
open, API polling every 3 s, the DMX test at the same time):

* *WiFi driver buffers capped* (`__wrap_esp_wifi_init` in `net.cpp`, every build): the Arduino core starts the driver
  with 32 dynamic RX and 32 dynamic TX buffers of ~2.3 kB, so a burst of traffic could take ~148 kB, more than is ever
  free. Now 12 RX + 16 TX (~65 kB at most); frames over that are dropped by the driver (TCP repeats them). Same load,
  A/B: without the cap the free heap fell to **412 B** and the DMX test stopped half way (no RDM answer); with it the
  lowest was 5.3 to 9.6 kB and all 22 DMX checks passed.
* *TLS admission* (`tlsdyn.cpp`): a handshake's heap is now what mbedtls itself holds (`--wrap=mbedtls_calloc/free`),
  not the drop of the free heap meanwhile (that counted other tasks' buffers too and pushed the limit to 53 kB). The
  limit is back at 45 kB; 48 of 50 page loads succeeded (was 9 to 12 of 20).
* *Fleet page* served as gzip with an ETag (see "Web page source").

Bench diagnostics: USB `tls` / `tls clear` (sessions, refusals, handshake heap, lowest free heap and in which activity
it happened), `heap` / `heap clear` (bench build only, `heapwatch.cpp`: every allocation made while less than 20 kB is
free, per task and caller; map a caller with `riscv32-esp-elf-addr2line -e <elf> <addr>`).

## USB commands

| command | what | builds |
|---|---|---|
| `help`, `info`, `status`, `events` | lists, pin map, state/voltages, event log | all |
| `adc [n]` | raw / pin mV / rail V of VBAT_DIV, VFIRE_SNS, MUX_ADC; OE_RB (§5 steps 3–7) | all |
| `mux <0-23\|park>` | select one channel on the mux for a meter (§5 step 8) | all |
| `scan`, `selftest`, `t0`, `chain`, `batt` | continuity table / full self-test / T0 / T1 / loaded-battery test | all |
| `led test\|off\|status` | colour test + chase (chain order, bridged LEDs) | all |
| `bench ledstep [ms] [n]` | U11 load step 0 → ~0.28 A via the LEDs (§5 step 11; U9 needs an external load) | all |
| `wifi` | WiFi mode (setup / fleet AP), SSID, password, WiFi-QR payload | show, bench |
| `resetpw` | new random admin password, printed once; ends all web sessions (also in FAULT, not armed) | all |
| `hotspot <ssid> [password]` / `hotspot clear` | the phone hotspot / external WiFi the master joins (as the Settings card; password echo masked; not armed) | show, bench |
| `setpw [password]` | set the admin password (up to 64 characters, no spaces; none = no sign-in; the console echo is masked); ends all web sessions (not armed, not in FAULT) | all |
| `wifiap <name> <pw>` | this node's WiFi name (1..15) and WPA2 password (8..23); reboots; same on every node of a fleet (not armed) | all |
| `factoryreset YES` | erase admin password, fleet identity, WiFi/hotspot credentials, settings; reboot into setup mode (also in FAULT, not armed) | all |
| `name <x>`, `birthtime <ms>` | settings | all |
| `dmx`, `dmx on\|off`, `dmx universe <artnet> <sacn>`, `dmx addr <n>` | DMX/RDM over the network (see "DMX / RDM"); also as a fleet command | show, bench |
| `reboot` | outputs safe, then RTC-watchdog system reset (refused while armed) | all |
| `arm YES`, `disarm`, `stop` | arm (pre-arm checks + ramp) / disarm / hard stop | show, bench |
| `fire <ch> [ms]` | one pulse on channel 0–23 (= jack 1–24), with the per-channel rules | show, bench |
| `override <ch> on\|off`, `pulse <ms>`, `armbutton on\|off` | per-channel override / default pulse / BOOT confirmation for web arming | show, bench |
| `seq show\|start\|clear\|log` | cue list (load it from the web UI); `log`: the last 16 executed cues (fleet time, lateness, task gap before them), the cue wait (sleeps, timer wake lateness, busy part) | show, bench |
| `seq start @<fleet ms>` | start the loaded list at that fleet time (what the master sends for the fleet Start; refused unless synced and 20 ms .. 10 s ahead) | show, bench |
| `ledmon <s>` | log every change of the head LEDs (pattern, colour, overlays, lit channel LEDs) with the fleet time for s seconds (≤ 600; 0 = off) | all |
| `stacks`, `stacks clear` | task stacks: now and the lowest on this build since power-on (kept over resets), previous build; clear the record | all |
| `identify`, `lednum` | all LEDs blink white 10 s / blink the node number on head 1 again | all |
| `bench simarm <s>` | SIMULATED arming for s seconds (≤ 600, 0 = off): a cue list starts and runs with its exact timing, every cue is only logged (`SIM cue …`), nothing is driven; also in FAULT; ends at the end of the list, by STOP / disarm; also as a fleet command (`cmd all bench simarm 120`); no NVS writes meanwhile | bench |
| `bench armedge <n> [hold_ms]` | n arm/disarm cycles for the Vgs < 0.3 V scope test | bench |
| `bench jack <ch> <n> [ms] YES` | n × pulse (≤ 8 ms, default 5) into a shorted plug on `<ch>`, all other jacks empty, ≥ 2 s apart | bench |
| `bench wdtstall YES` | stall the safety task (not armed) so the RTC watchdog (2 s) resets the chip; the boot log then shows `boot before: 0x10` | bench |
| `ota` | firmware slot + state (rollback), version, build hash, next slot | all |
| `mesh`, `meshm` | mesh diagnostics (= `GET /api/diag`) / mesh view and link matrix (= `GET /api/mesh`), JSON | show, bench |
| `meshctl <lrrx> <lrtx> <hello> <revert_s> [1]` | radio test controls (-1 = unchanged, last 1 = whole fleet), RAM only | show, bench |
| `meshdrop <pct> <maskhex> <revert_s> [node]` | receive drop test (see "Fleet phase 4"), RAM only, reverts | show, bench |
| `fleet`, `cmdres` | fleet record + alarms (= `GET /api/fleet`) / remote command results (= `GET /api/cmd`), JSON | show, bench |
| `cmd <n\|all> <command>` | remote command through the master (= `POST /api/cmd`) | show, bench |
| `rekey` | rotate the fleet key now (master only) | show, bench |

While armed or during a sequence only `help/info/status/events/adc/stop/disarm/fire/seq` run. In FAULT
only `status/info/events/adc/batt/name/seq clear|show/reboot/wifi/resetpw/factoryreset` (and `stop`) run. USB
`stop` also floods the STOP to the whole fleet.

## How §6 is implemented

| rule (§6) | implementation |
|---|---|
| Boot 1–2: level 0 before direction; GPIO5/6/7 low, lowest drive; GPIO21/GPIO2 inputs, no pulls | `hw_early_pin_init()` from a C++ constructor (before `setup()`) |
| Boot 3: no SPI default pins, no CS, RCLK plain GPIO, no UART TX on 20/4, USB console | chain bit-banged on GPIO5/6/7/21 (deviation 1); `#error` without CDCOnBoot; UART0 never started |
| Boot 4: IDLE shifted, latched, shifted again and compared; marker bit | `safety_boot()`; IDLE = mux parked + marker in U1 QG |
| Boot 5: OE_RB = 1; pulldown test GPIO4, then GPIO20 with VFIRE watched | `hw_pulldown_test_fw_oe/arm()` (internal pull-up 200 µs), VFIRE peak over 6 ms |
| Boot 6: RTC WDT stage 0 = system reset, ≤ 100 ms armed; brown-out ≈ 2.9 V; panic releases the pins; never a CPU-only reset | WDT 60 ms nominal armed (set before FW_ARM), 2 s disarmed, fed only by the safety task; stage action RTC reset (whole chip incl. the watchdog, like power-on: the earlier "system reset" left the watchdog running and looped the chip in the ROM, seen 2026-11-28; bench `bench wdtstall YES` proves a clean boot, reset reason 0x10 in the boot log); level 4 + brown-out callback; `--wrap=esp_panic_handler_feed_wdts` + Arduino panic hook + shutdown handler → `hw_release_arm_pins_raw()`; `reboot` via the RTC WDT |
| Boot 7: armed state never stored | NVS holds serial, password hash, fleet identity (incl. AP/hotspot credentials), TLS certificate, settings only |
| Shift discipline | `hw_chain_apply()`: refuses while FW_OE is commanded or its pad is high; load = shift ~W, W (expect ~W), W (expect W); non-zero latch needs OE_RB = 1 |
| OE_RB timing and polling | `hw_oe_rb_wait()` in every OE phase / pulse (polled right after GPIO4 goes low); supervisor: armed 1 ms → disarm + fault, disarmed 5 ms → fault |
| Self-tests T0–T5, OE phases end with zeros latched while FW_OE on, ≥ 5 µs; T3 last; one-short note | `t0_rail_dead` (full capped LED frame stream), `t1_chain`, `t2_oe_off_ones`, `t5_walking_one`, `t3_oe_on_zeros` (T4 = T3 + stream); `oe_phase_end()`; `enter_fault()` latches zeros first too |
| Before every arming | `prearm_checks()` + `battery_check()` |
| Arming ramp | `do_arm()`: zeros latched, FW_OE on, TX power min, WDT 60 ms, FW_ARM on; ≥ 0.5 × at 1.5 ms (lag-corrected), ≥ 0.9 × at 25 ms; zeros latched, 5 µs, FW_OE off |
| Firing 1–6 | `do_fire()`: preconditions (+ 20 ms gap), W loaded + verified, OE_RB, RCLK, IDLE pre-loaded, RMT one-shot (static symbol, non-blocking), OE_RB 0 in 10 µs, short abort at 1.5 ms, bridge-open end, software end 0.5 ms before the RMT backstop by latching IDLE with FW_OE on, then GPIO4 plain low, OE_RB 1 in 10 µs, RMT stop; abort then FW_ARM low + dead-rail proof |
| Disarm, loss of power | `disarm_internal()`, `supervise()` (VSYS < 3.5 V > 2 ms outside pulses + 20 ms; rest < 4.0 V; rail collapse; ADC stall 50 ms → fault) |
| Limits | LED cap; chain ~400 kHz; 7 ms mux settle; safety task priority 24 (above WiFi) |

## Deviations from the letter of §6

1. **Chain bit-banged instead of SPI2** — same pins, no CS, ≤ 1 MHz, lowest drive; readback sampled before
   each rising edge (SPI mode 0 would be marginal with the 10k into GPIO21); the SPI peripheral, whose
   default clock pin is GPIO4 = FW_OE, is never started.
2. **T5 "the others unchanged"** is checked indirectly (commanded channel ~1.05 V with the mux on it, VFIRE
   dead, channel back to baseline); reading other channels with a gate on would need a latch with FW_OE on.

## Untested — needs the board, a scope and the logic analyser

- Everything on hardware. Order: bring-up build → §5 1–9 + boot-glitch scope test → bench build → §5 10,
  arm-edge, jack endurance → show build.
- [verify] brown-out level 4 ≈ 2.92 V; RTC slow-clock tolerance vs the 60 ms armed WDT; RMT group clock
  with 1 MHz + 10 MHz channels (a failure shows as "LEDs FAIL" at boot); RMT idle level on GPIO4 while the
  channel is created (FW_ARM low and IDLE latched then); the panic wrap actually releasing the pins (`abort()`
  test with a scope on FW_ARM/FW_OE); temperature sensor and WiFi start/TX not disturbing ADC1 continuous
  (log VSYS/VFIRE frames; the ADC-stall detector faults if frames stop); abort latency under WiFi load.
- PMF actually offered by the AP (MFPC in a capture); the certificate accepted by an iPhone.
- Fleet phase 4 with a firing board: master lost while armed → stays armed + new master, BOOT confirmation from another node, fleet
  arm, takeover blocked while armed (tested only with a loaded cue list as the live state).
- Mesh: range outdoors, > 4 nodes, real phones (the tests used a Raspberry Pi as the client), behaviour while
  armed (WiFi TX power at minimum then: links weaken), the LED/fleet-clock alignment with a logic analyser.
- Calibrate: continuity thresholds (1.35 / 1.85 / 2.45 V at the pin) against real e-matches/dummies/plugs;
  `LED_MA_PER_COLOUR_MIN` (12 mA) with an ammeter (too high makes the battery check optimistic); PBKDF2
  login time; `LED_CH_POPULATED`; BOOT button reachable in the enclosure.
- Bridge-open detection (VSYS recovers ≥ 97 % after a ≥ 8 % sag) needs real e-matches on AA cells.
- `bench jack`: a dead short may trip the 1.5 ms short abort (lag-corrected VFIRE < 1.5 V) on the first
  pulse and disarm — then the supply/path cannot deliver the 8 A test current; decide on the bench.
- Panic / `esp_restart()` end in a CPU-only reset in IDF; the pins are released first (panic wrap,
  shutdown handler, brown-out callback) and their output enables stay cleared over that reset.
- Chain timing (bit-bang, readback before the edge): one logic-analyser capture of SCK/MOSI/SR_RB/RCLK.
- Phase 7: the head LED patterns on real WS2812 LEDs (colours, brightness, cap) and a WS2812 frame capture on RGB_DATA;
  the fleet show start with real arming and real pulses (tested with the bench simulation only), setup-mode pulse and
  2-digit number blink on a node.
- Hardening (2026-11-29): the slept pulse gap, the STOP check before the RMT start and the arming refusal during a fleet
  update (firing board); the web capacity with real phones (the soak used a Raspberry Pi as the clients).

Production: never burn STRAP_JTAG_SEL; burn DIS_PAD_JTAG. Not included yet: fleet UI pages and WebSocket
(design phase 5; done), shows distributed to all nodes with a common start time (phase 7; done),
persistent show storage (cue lists live in RAM until reset).
