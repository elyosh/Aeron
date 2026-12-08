# Converts the network's trained PyTorch weights (a .pt state dict) to the
# TZA file that texture_restore.c reads, such as texture_restore.tza.
# Usage: uv run --with torch --with numpy python export_tza.py <model.pt> <out.tza>
#
# TZA is Open Image Denoise's weights format, which the emissive light bake
# also reads. The tensors keep the names of the PyTorch weights
# ("inp.weight", "start.0.c1.bias", ...), in 32-bit floats, with the weights
# in OIHW order. The option markers of the weights are copied too:
# "linear_merge", and "down_leak" with its slope.
#
# `wide` and `out` are replaced by "final": `out` is a 1x1 convolution that
# directly follows the 3x3 convolution `wide` with no ReLU between them, so
# together they are one 3x3 convolution from the detail stage's channels to
# 3, which gives the same result with 9% less work.
#
# To ship new weights: convert them, check that aeron_texture_restore
# --weights <out.tza> gives the same colors as PyTorch within 1 level, and
# replace texture_restore.tza with the new file. The build copies it to
# networks/. The mod importer hashes the file, so it converts the models
# again by itself.
import struct
import sys

import numpy as np
import torch

src, dst = sys.argv[1:3]
sd = torch.load(src, map_location="cpu", weights_only=True)
tensors = {}
for name, value in sd.items():
    if name.startswith(("wide.", "out.")):
        continue
    tensors[name] = value.double().numpy()
# The merge is done in 64-bit floats, then rounded once to 32 bits.
out = sd["out.weight"].double()[:, :, 0, 0]  # 3 x wide's channels
tensors["final.weight"] = torch.einsum("oc,cikl->oikl", out, sd["wide.weight"].double()).numpy()
tensors["final.bias"] = (out @ sd["wide.bias"].double() + sd["out.bias"].double()).numpy()

# TZA version 2: the magic 0x41D7, the version 2.0 and the offset of the table,
# then each tensor's data aligned to 64 bytes, then the table: the tensor
# count, and per tensor its name, rank, dims, layout, type and data offset.
data = bytearray(b"\0" * 64)
entries = []
for name, a in tensors.items():
    a = np.ascontiguousarray(a, dtype="<f4")
    data += b"\0" * (-len(data) % 64)
    layout = "oihw" if a.ndim == 4 else "x"
    entries.append((name, a.shape, layout, len(data)))
    data += a.tobytes()
table = len(data)
data += struct.pack("<I", len(entries))
for name, shape, layout, offset in entries:
    data += struct.pack("<H", len(name)) + name.encode() + struct.pack("<B", len(shape))
    data += b"".join(struct.pack("<I", d) for d in shape) + layout.encode() + b"f" + struct.pack("<Q", offset)
data[0:12] = struct.pack("<HBBQ", 0x41D7, 2, 0, table)
with open(dst, "wb") as f:
    f.write(data)
print("%s: %d tensors, %d bytes" % (dst, len(entries), len(data)))
