#!/usr/bin/env python3
"""Sign an OpenFireworks node firmware image for the web update (POST /api/ota).

usage: firmware/sign_fw.py <app.bin> <out.ota.bin> [private_key.pem]
Default key: private/ota_signing_key.pem (ECDSA P-256; never in the repository).

Output = 128-byte header + the unchanged app image:
  0   8  magic "OFWOTA01"
  8   4  app length (little endian)
  12  1  signature length n (DER, <= 72)
  13  3  reserved (0)
  16  72 ECDSA-P256 signature (DER) over SHA-256(app image), zero padded
  88  40 reserved (0)
The node verifies the signature with the public key compiled into the firmware (ota_pubkey.h) before it
switches the boot partition.
"""
import hashlib, os, struct, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
app_path, out_path = sys.argv[1], sys.argv[2]
key = sys.argv[3] if len(sys.argv) > 3 else os.path.join(ROOT, "private", "ota_signing_key.pem")
app = open(app_path, "rb").read()
if not app or app[0] != 0xE9:
    sys.exit("not an ESP app image: " + app_path)
sig = subprocess.run(["openssl", "dgst", "-sha256", "-sign", key], input=app, capture_output=True, check=True).stdout
if len(sig) > 72:
    sys.exit("unexpected signature length %d" % len(sig))
hdr = b"OFWOTA01" + struct.pack("<IB3x", len(app), len(sig)) + sig.ljust(72, b"\0") + b"\0" * 40
assert len(hdr) == 128
open(out_path, "wb").write(hdr + app)
print("signed %s: %d bytes, sha256 %s" % (out_path, len(app), hashlib.sha256(app).hexdigest()[:16]))
