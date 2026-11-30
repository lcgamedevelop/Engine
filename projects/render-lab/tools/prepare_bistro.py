"""Download the pinned Bistro archive and map the assets declared by Render Lab."""
import argparse
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import urllib.request
from zipfile import BadZipFile, ZipFile
import zlib

PROJECT = Path(__file__).resolve().parents[1]
ASSETS = PROJECT / "assets"
ARCHIVE_URL = "https://developer.nvidia.com/bistro"
ARCHIVE_SIZE = 894377473
ARCHIVE_SHA256 = "0d50e3c724c6c5da19f8eb99ad3f53e36fec37ffa2df9621f9ccf0603f3934e1"
ARCHIVE_ROOT = "Bistro_v5_2/"


@contextmanager
def staging_file(destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(
        dir=destination.parent, suffix=destination.suffix, delete=False
    ) as stream:
        temporary = Path(stream.name)
    try:
        yield temporary
        os.replace(temporary, destination)
    finally:
        temporary.unlink(missing_ok=True)


def verify_archive(archive):
    if archive.stat().st_size == ARCHIVE_SIZE:
        with archive.open("rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() == ARCHIVE_SHA256:
                return
    raise ValueError(f"Bistro v5.2 archive failed size or SHA-256 verification: {archive}")


def prepare_archive(archive):
    if archive.exists():
        verify_archive(archive)
        return
    print(f"Downloading Bistro v5.2 to {archive}", flush=True)
    with staging_file(archive) as temporary:
        with urllib.request.urlopen(ARCHIVE_URL, timeout=60) as source, temporary.open("wb") as out:
            remaining = ARCHIVE_SIZE
            while block := source.read(min(remaining + 1, 1024 * 1024)):
                remaining -= len(block)
                if remaining < 0:
                    raise ValueError("Bistro download exceeded the pinned archive size")
                out.write(block)
        verify_archive(temporary)


def crc32(path):
    value = 0
    with path.open("rb") as stream:
        while block := stream.read(1024 * 1024):
            value = zlib.crc32(block, value)
    return value


def extract(archive, member, destination):
    if (destination.is_file() and destination.stat().st_size == member.file_size
        and crc32(destination) == member.CRC):
        return
    with staging_file(destination) as temporary:
        with archive.open(member) as source, temporary.open("wb") as out:
            shutil.copyfileobj(source, out)


def map_assets(archive_path, texturec, blender, refresh_scenes):
    models = ASSETS / "models/bistro"
    textures = ASSETS / "textures/bistro"
    model_paths = [p.with_suffix("") for p in sorted(models.glob("*.fbx.meta"))]
    dds_paths = [p.with_suffix("") for p in sorted(textures.glob("*.dds.meta"))]
    png_paths = [p.with_suffix("") for p in sorted(textures.glob("*.png.meta"))]
    png_needed = [p for p in png_paths if not p.is_file() or not p.stat().st_size]
    if png_needed and texturec is None:
        raise ValueError("Provide --texturec for the courtyard atlas, or add texturec to PATH")
    with ZipFile(archive_path) as archive:
        dds = {
            Path(member.filename).stem.lower(): member
            for member in archive.infolist()
            if member.filename.startswith(ARCHIVE_ROOT + "Textures/")
            and member.filename.lower().endswith(".dds")
        }
        for path in model_paths:
            extract(archive, archive.getinfo(ARCHIVE_ROOT + path.name), path)
        for path in dds_paths:
            extract(archive, dds[path.stem], path)
        if png_needed:
            with tempfile.TemporaryDirectory(prefix="render-lab-atlas-") as scratch:
                for path in png_needed:
                    source = Path(scratch) / f"{path.stem}.dds"
                    extract(archive, dds[path.stem], source)
                    with staging_file(path) as temporary:
                        subprocess.run(
                            [texturec, "-f", str(source), "-o", str(temporary),
                             "-t", "RGBA8", "--linear"], check=True
                        )
                        if not temporary.stat().st_size:
                            raise ValueError(f"texturec produced no pixels for {path.name}")
        if blender:
            with tempfile.TemporaryDirectory(prefix="render-lab-hdr-") as scratch:
                source = Path(scratch) / "san_giuseppe_bridge_4k.hdr"
                extract(archive, archive.getinfo(ARCHIVE_ROOT + source.name), source)
                subprocess.run(
                    [blender, "--background", "--factory-startup", "--python-exit-code", "1",
                     "--python", str(PROJECT / "tools/prepare_environment.py"),
                     "--", str(source)], check=True
                )
    for source in sorted((PROJECT / "settings/bistro-scenes").glob("*.scene")):
        target = ASSETS / "scenes" / source.name
        if refresh_scenes or not target.is_file():
            with staging_file(target) as temporary:
                shutil.copyfile(source, temporary)
    print(
        f"Mapped {len(model_paths)} Bistro models, {len(dds_paths)} DDS textures "
        f"and {len(png_paths)} courtyard atlas inputs."
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path,
                        default=Path.home() / ".cache/render-lab/Bistro_v5_2.zip")
    parser.add_argument("--texturec", default=shutil.which("texturec"),
                        help="bgfx texturec executable for the five courtyard atlas inputs")
    parser.add_argument("--blender", help="Blender executable to prepare the optional IBL input")
    parser.add_argument("--refresh-scenes", action="store_true",
                        help="Recreate local scenes from the checked-in definitions")
    args = parser.parse_args()
    archive = args.archive.expanduser().resolve()
    if archive.is_relative_to(PROJECT):
        parser.error("Keep the original Bistro archive outside the Render Lab project")
    try:
        prepare_archive(archive)
        map_assets(archive, args.texturec, args.blender, args.refresh_scenes)
    except (OSError, ValueError, KeyError, BadZipFile, subprocess.CalledProcessError) as error:
        print(f"Cannot prepare Bistro: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
