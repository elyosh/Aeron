#!/usr/bin/env python3
"""Writes tests/update_test_feed.h: an update feed signed by OpenSSL.

aeron_update_test reads this feed to prove that the updater accepts the
signature that `openssl pkeyutl -sign` makes with an SLH-DSA-SHA2-192s key.
That is the command that signs the real feeds.

The script makes a new key pair every time it runs, so the header changes
every time. It deletes the private key when it ends. It needs OpenSSL 3.5
or later.

usage: update_test_feed.py [--openssl PROGRAM]
"""

import argparse
import base64
import hashlib
import json
import os
import subprocess
import tempfile

PLATFORMS = ["windows-x86_64", "linux-x86_64", "macos-arm64"]
KEY_SIZE = 48
SIGNATURE_SIZE = 16224
MIN_OS = {"windows-x86_64": "10.0.17763", "linux-x86_64": "2.31", "macos-arm64": "13.0"}


def feed_text():
    """Returns the JSON text of the feed. update_test.c checks these values."""
    packages = {}
    for index, platform in enumerate(PLATFORMS):
        packages[platform] = {
            "url": "https://example.org/download/game-70a22b3-{}-update.tar.zst".format(platform),
            "size": 51234567 + index,
            "unpacked_size": 143000000 + index,
            # The test can compute this hash: it is the hash of the platform's name.
            "sha512": hashlib.sha512(platform.encode("ascii")).hexdigest(),
            "min_os": MIN_OS[platform],
            "updater": 1,
            "config_version": 2,
        }
    feed = {
        "format": 1,
        "channel": "development",
        "build": 1532,
        "version": "70a22b3",
        "commit": "70a22b310abaeb96693a02865ae70cb074f1872d",
        "date": "2026-12-13T22:04:00Z",
        "notes": [
            "Fix the mod import crash with the NVIDIA driver on Wayland",
            "Light the Death Star tunnel with baked interior light",
        ],
        "notes_url": "https://example.org/releases/development",
        "packages": packages,
    }
    return json.dumps(feed, indent=2) + "\n"


def c_string(line):
    return '"' + line.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--openssl", default="openssl", help="the OpenSSL program to sign with")
    args = parser.parse_args()

    def openssl(*arguments):
        return subprocess.run([args.openssl, *arguments], check=True, stdout=subprocess.PIPE).stdout

    text = feed_text().encode("ascii")
    with tempfile.TemporaryDirectory() as folder:
        key = os.path.join(folder, "key.pem")
        public = os.path.join(folder, "public.pem")
        message = os.path.join(folder, "feed.json")
        signature_file = os.path.join(folder, "feed.sig")
        with open(message, "wb") as f:
            f.write(text)
        openssl("genpkey", "-algorithm", "SLH-DSA-SHA2-192s", "-out", key)
        openssl("pkeyutl", "-sign", "-inkey", key, "-in", message, "-out", signature_file)
        openssl("pkey", "-in", key, "-pubout", "-out", public)
        openssl("pkeyutl", "-verify", "-pubin", "-inkey", public, "-in", message,
                "-sigfile", signature_file)
        # The last 48 bytes of the DER form are the key itself.
        public_key = openssl("pkey", "-in", key, "-pubout", "-outform", "DER")[-KEY_SIZE:]
        with open(signature_file, "rb") as f:
            signature = f.read()
    if len(signature) != SIGNATURE_SIZE:
        raise SystemExit("the signature has {} bytes, not {}".format(len(signature), SIGNATURE_SIZE))
    version = openssl("version").decode("ascii").split(" (")[0].strip()

    feed = base64.b64encode(signature) + b"\n" + text
    lines = [
        "/* This file holds an update feed signed by `openssl pkeyutl -sign`,",
        " * and the public key that matches. tests/update_test_feed.py made it with",
        " * {}. Don't edit it: run the script again. */".format(version),
        "",
        "static const uint8_t k_openssl_key[{}] = {{".format(KEY_SIZE),
    ]
    for start in range(0, KEY_SIZE, 8):
        lines.append("\t" + " ".join("0x{:02x},".format(b) for b in public_key[start:start + 8]))
    lines += [
        "};",
        "",
        "/* The feed is longer than the 4095 characters that C99 promises for a",
        "   string. The compilers that build Aeron accept it. */",
        "#if defined(__GNUC__)",
        "#pragma GCC diagnostic push",
        '#pragma GCC diagnostic ignored "-Woverlength-strings"',
        "#endif",
        "static const char k_openssl_feed[] =",
    ]
    # The signature line is cut into short strings: some compilers refuse a
    # long one.
    pieces = []
    for line in feed.decode("ascii").splitlines(keepends=True):
        pieces += [line[start:start + 96] for start in range(0, len(line), 96)]
    for index, piece in enumerate(pieces):
        lines.append("\t" + c_string(piece) + (";" if index == len(pieces) - 1 else ""))
    lines += ["#if defined(__GNUC__)", "#pragma GCC diagnostic pop", "#endif"]

    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "update_test_feed.h")
    with open(out, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote {} with {}".format(out, version))


if __name__ == "__main__":
    main()
