"""Verify an exported cache read-only, or exercise the renderer in a temporary App cache."""

import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


OFFSET = 14695981039346656037
MASK = (1 << 64) - 1


def digest(blob, key=0):
    value = OFFSET ^ key
    for byte in blob:
        value = ((value ^ byte) * 1099511628211) & MASK
    return value


def inspect(root):
    entries = []
    for entry in sorted(root.glob("*/*/*")):
        if ".tmp-" in entry.name:
            continue
        version, device, state = entry.relative_to(root).parts
        if (not re.fullmatch(r"[0-9]+-(32|64)", version) or
                not all(re.fullmatch("[0-9a-f]{16}", part) for part in (device, state))):
            raise ValueError(f"Unexpected pipeline cache path {entry}")
        if not 40 < entry.stat().st_size <= (16 << 20) + 8:
            raise ValueError(f"Unexpected pipeline cache length {entry}")
        data = entry.read_bytes()
        if data[:8] != struct.pack("<II", 32, 1) or not any(data[16:32]):
            raise ValueError(f"Invalid Vulkan cache header {entry}")
        if digest(data[:32]) != int(device, 16):
            raise ValueError(f"Vulkan device identity mismatch {entry}")
        if digest(data[:-8], int(state, 16)) != int.from_bytes(data[-8:], "little"):
            raise ValueError(f"Pipeline cache checksum mismatch {entry}")
        entries.append(entry)
    if not entries:
        raise ValueError(f"No persisted pipelines in {root}")
    return entries


def exercise(binary):
    with TemporaryDirectory(prefix="engine-pso-") as directory:
        root = Path(directory) / "cache" / "vulkan-pso-v1"
        command = [binary, "--pipeline-cache-scene", directory]
        subprocess.run(command, check=True)
        entries = inspect(root)
        if len(entries) < 4:
            raise ValueError("The scene must create four cacheable graphics pipelines")
        # A reused and unchanged entry keeps this timestamp. Rewrites get the current time.
        epoch = 1_000_000_000
        for entry in entries:
            os.utime(entry, ns=(epoch, epoch))
        subprocess.run(command, check=True)
        inspect(root)
        reused = [entry for entry in entries if entry.stat().st_mtime_ns == epoch]
        if not reused or len(reused) == len(entries):
            raise ValueError("Expected a fresh device probe and at least one unchanged cache hit")

        # Mutate exclusively the isolated temporary files. Give the foreign UUID a valid digest.
        payload, truncated, foreign = entries[:3]
        data = bytearray(payload.read_bytes())
        data[32] ^= 1
        payload.write_bytes(data)
        truncated.write_bytes(truncated.read_bytes()[:32])
        data = bytearray(foreign.read_bytes())
        data[16] ^= 1
        data[-8:] = digest(data[:-8], int(foreign.name, 16)).to_bytes(8, "little")
        foreign.write_bytes(data)
        subprocess.run(command, check=True)
        if not set((payload, truncated, foreign)).issubset(inspect(root)):
            raise ValueError("The renderer did not rebuild all damaged entries")
        print(f"Verified {len(entries)} graphics pipelines, {len(reused)} reused unchanged")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--inspect", type=Path, metavar="VULKAN_PSO_V1")
    group.add_argument("--exercise", type=Path, metavar="WINDOW_RENDER_TEST")
    args = parser.parse_args()
    try:
        if args.inspect:
            entries = inspect(args.inspect)
            print(f"Verified {len(entries)} graphics pipelines")
        else:
            exercise(args.exercise.resolve())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))


if __name__ == "__main__":
    main()
