#!/usr/bin/env bash
# Build the OpenFireworks v2 respin-3 firmware with arduino-cli (esp32 core 3.3.x).
#   firmware/build.sh            bring-up build (no arming code, no network)
#   firmware/build.sh show       show firmware (OFW_SHOW=1: arming, firing, sequences, HTTPS web UI)
#   firmware/build.sh bench      show firmware + live-rail bench tests (OFW_BENCH=1)
#   firmware/build.sh [show|bench] upload /dev/ttyACM0
# Output: build/fw_v2/<variant>/ (binaries, signed <name>.ota.bin for the web update, build log).
# Partition table: openfireworks_node_v2/partitions.csv (two 1.69 MB app slots). Runs capped (nice, 2 jobs).
set -euo pipefail
cd "$(dirname "$0")/.."
VARIANT=bringup
FLAGS=""
if [[ "${1:-}" == "show" ]]; then VARIANT=show; FLAGS="-DOFW_SHOW=1"; shift; fi
if [[ "${1:-}" == "bench" ]]; then VARIANT=bench; FLAGS="-DOFW_BENCH=1 -DOFW_HEAPWATCH=1 ${OFW_EXTRA:-}"; shift; fi
# web capacity (docs/FLEET_DESIGN.md 12h): the core's network event task used at most ~0.6 kB of its 4 kB stack (no
# event callbacks of ours run there; the core's own station handlers do, e.g. at a hotspot loss); 3 kB
FLAGS+=" -DARDUINO_NETWORK_EVENT_TASK_STACK_SIZE=3072"
# show/bench: TLS record buffers on demand (tlsdyn.cpp wraps these mbedtls functions)
WRAP=""
if [[ "$VARIANT" != "bringup" ]]; then
  for f in setup handshake read write free session_reset close_notify send_alert_message set_bio; do WRAP+=" -Wl,--wrap=mbedtls_ssl_$f"; done
  WRAP+=" -Wl,--wrap=mbedtls_calloc -Wl,--wrap=mbedtls_free"
fi
# bench: heapwatch.cpp counts who allocates while the free heap is low
if [[ "$VARIANT" == "bench" ]]; then
  for f in malloc calloc realloc heap_caps_malloc heap_caps_calloc; do WRAP+=" -Wl,--wrap=$f"; done
fi
# fleet web page: webui_src/webui_fleet.html -> webui.h (generated; only rewritten when it changes)
SRC=firmware/openfireworks_node_v2
python3 firmware/tools/gen_webui.py
# source hash + variant -> build_info.h (regenerated on every build, excluded from its own hash). The variant is part
# of the hash, so a bench and a show build of the same sources never look like the same build in the fleet.
HASH=$( (cat $(ls $SRC/*.h $SRC/*.cpp $SRC/*.ino | grep -v build_info.h | sort); echo "variant=$VARIANT") | sha256sum | cut -c1-12)
printf '#pragma once\n#define OFW_BUILD_HASH "%s"\n' "$HASH" > $SRC/build_info.h
FQBN="esp32:esp32:esp32c3:CDCOnBoot=cdc,CPUFreq=160,FlashMode=qio,FlashSize=4M,PartitionScheme=custom,DebugLevel=none"
OUT="build/fw_v2/$VARIANT"
mkdir -p "$OUT"
nice -n 19 arduino-cli compile --fqbn "$FQBN" --jobs 2 --warnings all \
  --build-property "compiler.cpp.extra_flags=$FLAGS" --build-property "compiler.c.extra_flags=$FLAGS" \
  --build-property "compiler.c.elf.extra_flags=-Wl,--wrap=esp_panic_handler_feed_wdts -Wl,--wrap=esp_wifi_init$WRAP" \
  --build-property "upload.maximum_size=1769472" \
  --build-path "$OUT/tmp" --output-dir "$OUT" \
  firmware/openfireworks_node_v2 2>&1 | tee "$OUT/build.log"
# Signed image for the web update (POST /api/ota); needs the owner's key private/ota_signing_key.pem.
if [[ -f private/ota_signing_key.pem && -f "$OUT/openfireworks_node_v2.ino.bin" ]]; then
  python3 firmware/sign_fw.py "$OUT/openfireworks_node_v2.ino.bin" "$OUT/openfireworks_node_v2.ota.bin" | tee -a "$OUT/build.log"
else
  echo "note: no private/ota_signing_key.pem -- no signed .ota.bin" | tee -a "$OUT/build.log"
fi
if [[ "${1:-}" == "upload" ]]; then
  arduino-cli upload --fqbn "$FQBN" --input-dir "$OUT" -p "${2:?serial port}" firmware/openfireworks_node_v2
fi
