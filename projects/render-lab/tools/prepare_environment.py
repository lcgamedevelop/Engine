"""Normalize the original HDR into half-float range without changing lighting ratios."""
import json
import sys
from pathlib import Path

import bpy
import numpy as np

PROJECT = Path(__file__).resolve().parents[1]
source = Path(sys.argv[sys.argv.index("--") + 1])
destination = PROJECT / "assets/textures/bistro/san-giuseppe-bridge.hdr"
image = bpy.data.images.load(str(source), check_existing=False)
pixels = np.empty(len(image.pixels), dtype=np.float32)
image.pixels.foreach_get(pixels)
rgba = pixels.reshape(-1, 4)
maximum = float(rgba[:, :3].max())
minimum = float(rgba[:, :3].min())
if not np.isfinite(pixels).all() or minimum < 0:
    raise RuntimeError("Environment contains invalid linear radiance")
scale = 1.0
while maximum * scale > 65216:
    scale *= 0.5
rgba[:, :3] *= scale
output = bpy.data.images.new("Normalized Bistro HDR", width=image.size[0], height=image.size[1],
                             float_buffer=True, is_data=True)
output.pixels.foreach_set(pixels)
output.file_format = "HDR"
temporary = destination.with_name(destination.stem + "-staging.hdr")
output.filepath_raw = str(temporary)
output.save()
temporary.replace(destination)
receipt = {"sourceMaximum": maximum, "sourceMinimum": minimum,
           "scale": scale, "intensityCompensation": 1.0 / scale, "size": list(image.size),
           "sourceFingerprint": [source.stat().st_size, source.stat().st_mtime_ns]}
(PROJECT / "cache/hdr-normalization.json").write_text(json.dumps(receipt, indent=2) + "\n")
print("HDR_NORMALIZATION " + json.dumps(receipt), flush=True)
