"""Checks what the cooker does with a KHR_texture_transform in the source file.

    python3 texture_transform.py --cooker AERON_GLTF_COOK

The test cooks copies of the example model (../example) and checks:
- a base colour texture with an offset and a scale: the cooked material has
  the place of the picture on its page combined with them;
- a transform that changes nothing: the texture may still repeat;
- the errors: a transform that leaves the picture, coordinates that repeat
  it, and a rotation.
"""

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

from skin_layers import EXAMPLE, cook


def build(folder, transform=None, repeat=1):
    """A copy of the example. Its first material gets `transform`, and the
    texture coordinates of its panel go from 0 to `repeat`."""
    shutil.copytree(EXAMPLE, folder)
    path = os.path.join(folder, "panel.gltf")
    doc = json.load(open(path))
    if transform:
        doc["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]["extensions"] = {
            "KHR_texture_transform": transform}
        doc.setdefault("extensionsUsed", []).append("KHR_texture_transform")
    accessor = doc["accessors"][doc["meshes"][0]["primitives"][0]["attributes"]["TEXCOORD_0"]]
    view = doc["bufferViews"][accessor["bufferView"]]
    start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
    name = os.path.join(folder, doc["buffers"][0]["uri"])
    data = bytearray(open(name, "rb").read())
    for k in range(2 * accessor["count"]):
        value, = struct.unpack_from("<f", data, start + 4 * k)
        struct.pack_into("<f", data, start + 4 * k, value * repeat)
    open(name, "wb").write(data)
    json.dump(doc, open(path, "w"))
    return path


def placed(doc):
    """The offset and scale of the first material's base colour texture."""
    transform = doc["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]["extensions"]["KHR_texture_transform"]
    return transform.get("offset", [0, 0]) + transform.get("scale", [1, 1])


def check_places(cooker, scratch, failures):
    plain = cook(cooker, build(os.path.join(scratch, "plain")), failures)
    part = cook(cooker, build(os.path.join(scratch, "part"), {"offset": [0.25, 0.5], "scale": [0.5, 0.125]}), failures)
    same = cook(cooker, build(os.path.join(scratch, "same"), {"offset": [0, 0], "scale": [1, 1]}, 3), failures)
    if not plain or not part or not same:
        return
    x, y, w, h = placed(plain)
    expected = [x + 0.25 * w, y + 0.5 * h, 0.5 * w, 0.125 * h]
    if any(abs(a - b) > 1e-5 for a, b in zip(placed(part), expected)):
        failures.append("part of a picture: %s, expected %s" % (placed(part), expected))
    if placed(same) != placed(plain):
        failures.append("a transform that changes nothing: %s, expected %s" % (placed(same), placed(plain)))


def check_errors(cooker, scratch, failures):
    for label, transform, repeat, expect in (
            ("leaves the picture", {"offset": [0.75, 0], "scale": [0.5, 1]}, 1, "uses U from 0 to 1"),
            ("repeats", {"scale": [0.5, 0.25]}, 2, "uses U from 0 to 2"),
            ("rotation", {"rotation": 1}, 1, "has a rotation or a scale of 0")):
        path = build(os.path.join(scratch, label.replace(" ", "_")), transform, repeat)
        run = subprocess.run([cooker, path, "--out", os.path.splitext(path)[0] + ".glb", "--quality", "fast"],
                             capture_output=True, text=True)
        if run.returncode == 0 or expect not in run.stderr:
            failures.append("%s: expected a failure with '%s', got %d: %s" % (
                label, expect, run.returncode, run.stderr.strip()[-200:]))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--cooker", required=True)
    args = parser.parse_args()
    cooker = os.path.abspath(args.cooker)
    scratch = tempfile.mkdtemp(prefix="aeron_texture_transform_")
    failures = []
    try:
        check_places(cooker, scratch, failures)
        check_errors(cooker, scratch, failures)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    for failure in failures:
        print("FAIL " + failure)
    print("texture transform: %s" % ("ok" if not failures else "%d problem(s)" % len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
