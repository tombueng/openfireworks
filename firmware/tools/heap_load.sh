#!/bin/bash
# Fixed load for heap A/B on board 1: two browsers kept open (reload every 20 s), API polling, the DMX test.
# Prints the DMX test result and the node's heapwatch/tls lows. Run from the repo root on a bench build (USB on board 1).
# A/B of the WiFi buffer cap (net.cpp): OFW_EXTRA=-DOFW_WIFI_NOCAP=1 firmware/build.sh bench upload <port>, then this.
P=$(ls /dev/ttyACM* | head -1)
usb() { timeout 20 python3 - "$P" "$@" <<'PY'
import serial,time,sys
s=serial.Serial(sys.argv[1],115200,timeout=0.3)
time.sleep(0.3); s.write(b'\n'); time.sleep(0.5); s.read(65536)
for c in sys.argv[2:]:
    s.write((c+'\n').encode()); time.sleep(2.5)
t=s.read(65536).decode(errors='replace')
print('\n'.join(l for l in t.splitlines() if l.startswith(('tls: refused','tls: hand','tls: lowest','heap: alloc'))))
PY
}
usb "heap clear" "tls clear" >/dev/null
R=tools/render
node $R/soak.mjs https://192.168.178.97/ 200 & node $R/soak.mjs https://192.168.178.97/ 200 &
sudo timeout 150 python3 firmware/tools/dmx_test.py 192.168.178.97 99 > build/heap_load_dmx.log 2>&1 &
for i in $(seq 65); do curl -sk --compressed -m 8 -o /dev/null https://192.168.178.97/api/session; sleep 3; done
wait
echo "dmx PASS $(grep -c PASS build/heap_load_dmx.log) FAIL $(grep -c FAIL build/heap_load_dmx.log)"
usb heap tls
