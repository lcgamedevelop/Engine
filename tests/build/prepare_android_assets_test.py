"""Validate delivery with the standard library and the configured host FlatBuffers compiler."""

import importlib.util
from argparse import Namespace
import json
import os
import shutil
from pathlib import Path

UNICODE = dict(
    line.split("\t", 1) for line in
    (Path(__file__).resolve().parents[2] / "tests/support/fixtures/unicode.tsv")
    .read_text(encoding="utf-8").splitlines()
)

import random
import re
import subprocess
import sys
import struct
import tempfile
import unittest
import zipfile
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
SPEC = importlib.util.spec_from_file_location(
    "prepare_android_assets", ROOT / "scripts/prepare_android_assets.py"
)
PACK = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PACK)
import build_android as build
import resource_catalog as catalog
from resource_catalog import FNV_MASK, FNV_OFFSET, FNV_PRIME, catalog_entries


class BufferBuilder:
    """Test FlatBuffers builder implementing only the actual table layouts required by these checks."""

    def __init__(self, identifier):
        self.data = bytearray(8)
        self.data[4:8] = identifier

    def align(self, boundary):
        self.data.extend(bytes((-len(self.data)) % boundary))

    def pointer(self, location, target):
        struct.pack_into("<I", self.data, location, target - location)

    def table(self, count):
        self.align(2)
        vtable = len(self.data)
        self.data.extend(struct.pack("<HH", 4 + count * 2, 8 + count * 8))
        self.data.extend(b"".join(struct.pack("<H", 8 + index * 8) for index in range(count)))
        self.align(8)
        start = len(self.data)
        self.data.extend(bytes(8 + count * 8))
        struct.pack_into("<i", self.data, start, start - vtable)
        return [start + 8 + index * 8 for index in range(count)], start

    def text(self, location, value):
        self.align(4)
        encoded = value.encode()
        start = len(self.data)
        self.data.extend(struct.pack("<I", len(encoded)) + encoded + b"\0")
        self.pointer(location, start)

    def number(self, location, value, fmt="<I"):
        struct.pack_into(fmt, self.data, location, value)


def checksum(contents):
    value = FNV_OFFSET
    for byte in contents:
        value = ((value ^ byte) * FNV_PRIME) & FNV_MASK
    return f"{value:016x}"


def resource_entry(payload, number=1, kind=1, path="scripts/game.ts", module="scripts/game.js"):
    guid = f"30000000-0000-4000-8000-{number:012x}"
    header = BufferBuilder(b"ERSH")
    fields, root = header.table(5)
    header.number(0, root)
    header.text(fields[0], guid)
    header.number(fields[1], kind, "<B")
    header.number(fields[2], 2)
    header.number(fields[3], 8 + len(header.data), "<Q")
    header.number(fields[4], len(payload), "<Q")
    entity = b"ERS2" + struct.pack("<I", len(header.data)) + header.data + payload
    return {
        "guid": guid,
        "logical": path,
        "kind": kind,
        "module": module,
        "header_size": 8 + len(header.data),
        "entity": bytes(entity),
        "path": "gen/" + guid,
        "offset": 0,
        "dependencies": [],
    }


def catalog_fixture(entries, target="android"):
    flatc = os.environ.get("ENGINE_FLATC_EXECUTABLE") or shutil.which("flatc")
    if not flatc:
        raise RuntimeError("Delivery tests require the configured host ENGINE_FLATC_EXECUTABLE")
    document = {
        "schema_version": 4,
        "revision": "fixture-guid-catalog",
        "target_platform": target,
        "entries": [{
            "guid": entry["guid"], "path": entry["logical"], "kind": entry["kind"],
            "content_hash": checksum(entry["entity"]), "content_size": len(entry["entity"]),
            "dependencies": entry["dependencies"],
            "stream_dependencies": entry.get("stream_dependencies", []),
            "module_path": entry["module"], "format_version": 2,
            "header_size": entry["header_size"],
            "location": {"mount": "content", "path": entry["path"],
                         "offset": entry["offset"], "length": len(entry["entity"])}
        } for entry in entries]
    }
    with tempfile.TemporaryDirectory(prefix="engine-catalog-schema-") as directory:
        root = Path(directory)
        source = root / "catalog.json"
        source.write_text(json.dumps(document), encoding="utf-8")
        subprocess.check_call([flatc, "--binary", "--strict-json", "-o", str(root),
                               str(ROOT / "include/schemas/runtime/asset_catalog.fbs"), str(source)],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return (root / "catalog.bin").read_bytes()


class AndroidBuildArgumentTest(unittest.TestCase):
    def test_asset_builder_argument_reaches_native_configuration(self):
        with tempfile.TemporaryDirectory(prefix="engine-android-command-") as directory:
            root = Path(directory).resolve()
            sdk = root / "sdk"
            sdk.mkdir()
            (sdk / "source.properties").write_text("Pkg.Revision = 30.0.16248370\n")
            (sdk / "bin").mkdir()
            (sdk / "bin" / ("java.exe" if build.os.name == "nt" else "java")).write_text("")
            builder = root / "host builder with spaces"
            builder.write_text("fixture only")
            builder.chmod(0o755)
            project_settings = root / "projects/showcase/settings"
            project_settings.mkdir(parents=True)
            template = ROOT / "projects/showcase/settings/editor-android.toml"
            (project_settings / template.name).write_text(
                template.read_text().replace("code = 1", "code = 0")
            )
            # The native configure/build step is mocked below. Supply its staged catalog.
            assets = root / "build/android-arm64-debug/android/assets"
            assets.mkdir(parents=True)
            (assets / "catalog.bin").write_bytes(catalog_fixture([resource_entry(b"fixture JS")]))
            commands = []

            def record(command):
                commands.append(command)
                if ":app:assembleDebug" in command:
                    apk = root / "build/android-gradle/debug/outputs/apk/debug/app-debug.apk"
                    apk.parent.mkdir(parents=True)
                    with zipfile.ZipFile(apk, "w") as archive:
                        archive.writestr("lib/arm64-v8a/libmain.so", b"fixture ELF")
                        archive.writestr("assets/catalog.bin", b"fixture catalog")

            with (
                mock.patch.object(build, "ROOT", root),
                mock.patch.object(build, "require_directory", return_value=sdk),
                mock.patch.object(build, "gradle_command", return_value=["fixture-gradle"]),
                mock.patch.object(build.shutil, "which", return_value="fixture-cmake"),
                mock.patch.object(build.subprocess, "check_output", return_value="Gradle 9.8.2"),
                mock.patch.object(build, "run", side_effect=record),
                mock.patch("builtins.print"),
                mock.patch.object(
                    build.sys, "argv", ["build_android.py", "--asset-builder", str(builder)]
                ),
            ):
                self.assertEqual(build.main(), 0)
            gradle = next(command for command in commands if ":app:assembleDebug" in command)
            self.assertIn("-PengineFullscreen=true", gradle)
            self.assertIn("-PengineMinSdk=28", gradle)
            self.assertIn("-PengineTargetSdk=36", gradle)
            self.assertIn("-PengineCompileSdk=36", gradle)
            self.assertIn("-PengineVersionName=0.1.0", gradle)
            self.assertIn("-PengineVersionCode=1", gradle)
            self.assertIn("-DENGINE_ANDROID_ASSET_BUILDER=" + str(builder.resolve()), commands[0])
            self.assertIn(
                "-DENGINE_ANDROID_PROJECT=" + str((root / "projects/showcase").resolve()),
                commands[0],
            )

    def test_prepare_uses_explicit_android_target_without_shell(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            builder = root / "asset builder $literal"
            project = root / "project with spaces"
            compiled = root / "compiled resources"
            compiled.mkdir()
            receipt = {"status": "ok", "targetPlatform": "android", "output": str(compiled)}
            with mock.patch.object(
                PACK.subprocess,
                "run",
                return_value=mock.Mock(returncode=0, stdout=json.dumps(receipt)),
            ) as run:
                self.assertEqual(PACK.compile_catalog(project, builder), compiled)
            self.assertEqual(
                run.call_args.args[0],
                [
                    str(builder.resolve()),
                    "--project",
                    str(project),
                    "--package",
                    "--target",
                    "android",
                    "--manifest",
                    "settings/editor-resource-build.toml",
                ],
            )
            self.assertNotIn("shell", run.call_args.kwargs)


class PrepareAndroidAssetsTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="engine-android-assets-")
        self.root = Path(self.temporary.name).resolve()
        self.project = self.root / UNICODE["android_project"]
        for name in ("settings", "assets", "cache"):
            (self.project / name).mkdir(parents=True)
        for source in (ROOT / "projects/showcase/settings").glob("runtime-*.toml"):
            shutil.copy2(source, self.project / "settings" / source.name)
        self.source = self.project / "cache/build/android"
        self.source.mkdir(parents=True)
        self.output = self.root / "android/assets"
        (self.output / "v8").mkdir(parents=True)
        (self.output / "v8/icudtl.dat").write_bytes(b"ICU data must survive")
        self.entries = [resource_entry(b"export default class Game {}\n")]
        self.write_resources()

    def tearDown(self):
        self.temporary.cleanup()

    def test_apk_store_selects_only_precompressed_loose_textures_with_small_outer_savings(self):
        def texture(encoded, data):
            table = BufferBuilder(b"ETEX")
            fields, root = table.table(13)
            table.number(0, root)
            table.number(fields[6], 1, "<B")
            table.pointer(fields[12], len(table.data))
            table.data.extend(struct.pack("<I4IB3x", 1, 0, len(data), 0, len(data), encoded))
            table.pointer(fields[8], len(table.data))
            table.data.extend(struct.pack("<I", len(data)) + data)
            return bytes(table.data)

        entropy = random.Random(581).randbytes(65536)
        self.entries = [
            resource_entry(texture(encoding, data), i, kind=6, path=f"t{i}", module="")
            for i, (encoding, data) in enumerate([
                (1, entropy), (2, bytes(len(entropy))), (0, entropy), (1, entropy)
            ], start=1)
        ]
        self.entries[-1]["path"] = "packs/group"
        self.entries.append(resource_entry(b"fixture JS", 9))
        self.write_resources()
        rules = self.root / "apk-asset-store.txt"
        self.assertEqual(build.stored_asset_paths(self.source, rules), [self.entries[0]["path"]])
        with mock.patch.object(build, "store_chunked_texture", side_effect=AssertionError):
            self.assertEqual(build.stored_asset_paths(self.source, rules), [self.entries[0]["path"]])
        self.entries = self.entries[1:]
        self.write_resources()
        self.assertEqual(build.stored_asset_paths(self.source, rules), [])

    def test_apk_stores_zstd_mesh_files_only(self):
        # Standard Zstandard frame containing one raw "abc" block.
        compressed = bytes.fromhex("28 b5 2f fd 20 03 19 00 00 61 62 63")
        self.entries = [resource_entry(b"game"), *[
            resource_entry(payload, idx, kind=3, path=f"models/m{idx}", module="")
            for idx, payload in enumerate((compressed, b"plain mesh", compressed), start=2)
        ]]
        self.entries[-1]["path"] = "packs/group"
        self.write_resources()
        actual = build.stored_asset_paths(self.source, self.root / "apk-asset-store.txt")
        self.assertEqual(actual, [self.entries[1]["path"]])

    def test_skip_native_checks_the_project_assets_in_the_apk(self):
        self.prepare()
        preset = self.root / "build/android-arm64-release"
        preset.mkdir(parents=True)
        shutil.copytree(self.output, preset / "android/assets")
        cache = preset / "CMakeCache.txt"
        cache.write_text(f"ENGINE_ANDROID_PROJECT:PATH={self.project}\n")
        apk = self.root / "build/android-gradle/release/outputs/apk/release/app-release.apk"
        apk.parent.mkdir(parents=True)
        args = Namespace(
            backend="quickjs",
            config="release",
            skip_native=True,
            version_name=None,
            version_code=None,
            unsigned_bundle=None,
        )
        android = build.read_settings(ROOT / "projects/showcase/settings/editor-android.toml")[
            "android"
        ]
        catalog_bytes = (self.source / "catalog.bin").read_bytes()
        runtime_bytes = (self.output / "settings/runtime.json").read_bytes()
        contents = {
            "assets/catalog.bin": catalog_bytes,
            "assets/settings/runtime.json": runtime_bytes,
        }

        def assemble(command):
            self.assertIn(":app:assembleRelease", command)
            with zipfile.ZipFile(apk, "w") as archive:
                archive.writestr("lib/arm64-v8a/libmain.so", b"fixture ELF")
                for name, data in contents.items():
                    archive.writestr(name, data)

        with mock.patch.object(build, "ROOT", self.root), mock.patch.object(build, "run", assemble):

            def package():
                return build.package(args, self.project, android, None, ["gradle"])

            self.assertEqual(package(), 0)
            destination = self.root / "output/android/arm64/release/runtime/engine-showcase.apk"
            previous = destination.read_bytes()
            for name in tuple(contents):
                with self.subTest(name=name), mock.patch.dict(contents, {name: b"other project"}):
                    with self.assertRaisesRegex(ValueError, "do not match this project"):
                        package()
                    self.assertEqual(destination.read_bytes(), previous)
            snapshot = build.android_snapshot_path(self.project, android["package"])
            (snapshot / "cache/build/android").mkdir(parents=True)
            (snapshot / "cache/build/android/catalog.bin").write_bytes(catalog_bytes)
            cache.write_text(f"ENGINE_ANDROID_PROJECT:PATH={snapshot}\n")
            self.assertEqual(package(), 0)
            cache.write_text(f"ENGINE_ANDROID_PROJECT:PATH={self.project / 'cache/another-app'}\n")
            with self.assertRaisesRegex(ValueError, "another project"):
                package()

    def test_parallel_settings_ship_outside_the_resource_catalog(self):
        parallel = self.project / "settings/runtime-parallel.toml"
        settings = parallel.read_text(encoding="utf-8").replace("worker_limit = 3", "worker_limit = 2").replace(
            'worker_priority = "normal"', 'worker_priority = "low"')
        parallel.write_text(settings + "\n[platform.windows.threads]\nworker_limit=8\n", encoding="utf-8")
        (self.project / "settings/private.json").write_text("must not ship", encoding="utf-8")
        receipt = self.prepare()
        runtime = json.loads((self.output / "settings/runtime.json").read_text())
        self.assertEqual(runtime["parallel"]["threads"], {"worker_limit": 2, "worker_priority": "low"})
        self.assertNotIn("platform", runtime["parallel"])
        self.assertEqual(set(runtime), {"game", "engine", "parallel"})
        self.assertFalse((self.output / "settings/runtime-parallel.toml").exists())
        self.assertFalse((self.output / "settings/runtime-game.toml").exists())
        self.assertFalse((self.output / "settings/private.json").exists())
        self.assertEqual(receipt["file_count"], len(self.entries) + 1)
        previous = self.snapshot()
        (self.project / "settings/runtime-parallel.toml").write_text("invalid", encoding="utf-8")
        with self.assertRaises(ValueError):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)

    def test_invalid_source_structure_does_not_replace_previous_package(self):
        (self.project / "settings/runtime-parallel.toml").write_text(
            "worker_limit=4\n", encoding="utf-8"
        )
        previous = self.snapshot()
        with self.assertRaises(ValueError):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)

    def test_revision_change_during_copy_is_rejected(self):
        copy = catalog.copy_asset
        previous = self.snapshot()

        def changed(source, destination, limit):
            path = self.source / "catalog.bin"
            path.write_bytes(
                path.read_bytes().replace(b"fixture-guid-catalog", b"changed-guid-catalog")
            )
            return copy(source, destination, limit)

        with mock.patch.object(catalog, "copy_asset", side_effect=changed):
            with self.assertRaisesRegex(ValueError, "catalog changed"):
                self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

    def write_resources(self, target="android"):
        carriers = {}
        for entry in self.entries:
            carrier = carriers.setdefault(entry["path"], bytearray())
            needed = entry["offset"] + len(entry["entity"])
            carrier.extend(bytes(max(0, needed - len(carrier))))
            carrier[entry["offset"] : needed] = entry["entity"]
        for relative, contents in carriers.items():
            path = self.source / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(contents)
        (self.source / "catalog.bin").write_bytes(catalog_fixture(self.entries, target))

    def prepare(self):
        return PACK.prepare(self.project, self.output)

    def snapshot(self):
        return {
            path.relative_to(self.output).as_posix(): path.read_bytes()
            for path in self.output.rglob("*")
            if path.is_file()
        }

    def assert_clean(self):
        self.assertFalse(
            any(path.name.startswith(".assets-export-") for path in self.output.parent.iterdir())
        )

    def test_only_catalog_carriers_ship_and_output_is_deterministic(self):
        self.entries += [
            resource_entry(b"", 2, 0, UNICODE["empty_filename"], ""),
            resource_entry(b"\0\xff\x80\n", 3, 0, "binary.bin", ""),
        ]
        self.write_resources()
        (self.source / "assets.sqlite").write_bytes(b"editor only")
        (self.source / "gen/stale").write_bytes(b"not referenced")
        receipt = self.prepare()
        self.assertEqual(receipt, {"revision": "fixture-guid-catalog", "file_count": 4})
        self.assertEqual(
            set(self.snapshot()),
            {"catalog.bin", "v8/icudtl.dat", "settings/runtime.json"} | {entry["path"] for entry in self.entries},
        )
        self.assertFalse((self.output / "resource-manifest.json").exists())
        for entry in self.entries:
            self.assertEqual((self.output / entry["path"]).read_bytes(), entry["entity"])
        previous = self.snapshot()
        self.assertEqual(self.prepare(), receipt)
        self.assertEqual(self.snapshot(), previous)
        self.assertEqual((self.output / "v8/icudtl.dat").read_bytes(), b"ICU data must survive")
        self.assert_clean()

    def test_shared_package_copied_once_and_all_members_verified(self):
        # The packaging layer validates the typed entity envelope without decoding its payload.
        second = resource_entry(b"texture payload", 2, 6, "texture.png", "")
        first = self.entries[0]
        first["path"] = second["path"] = "packs/game"
        second["offset"] = len(first["entity"])
        self.entries.append(second)
        self.write_resources()
        receipt = self.prepare()
        self.assertEqual(receipt, {"revision": "fixture-guid-catalog", "file_count": 2})
        self.assertEqual(set(self.snapshot()), {"catalog.bin", "packs/game", "v8/icudtl.dat", "settings/runtime.json"})
        previous = self.snapshot()
        path = self.source / "packs/game"
        content = bytearray(path.read_bytes())
        content[-1] ^= 1
        path.write_bytes(content)
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

    def test_unindexed_carrier_tail_keeps_previous_snapshot(self):
        self.prepare()
        previous = self.snapshot()
        path = self.source / self.entries[0]["path"]
        with path.open("ab") as stream:
            stream.write(b"unindexed bytes")
        with self.assertRaisesRegex(ValueError, "byte limit"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

    def test_header_identity_checked_even_when_entity_hash_matches(self):
        self.prepare()
        previous = self.snapshot()
        entry = self.entries[0]
        entity = bytearray(entry["entity"])
        original = entry["guid"].encode()
        position = entity.find(original)
        self.assertGreater(position, 0)
        entity[position] = ord("4")
        entry["entity"] = bytes(entity)
        self.write_resources()
        with self.assertRaisesRegex(ValueError, "entity header does not match catalog"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)

    def test_unknown_resource_kind_preserves_previous_output(self):
        self.prepare()
        previous = self.snapshot()
        for kind in (22, 255):
            with self.subTest(kind=kind):
                self.entries = [
                    self.entries[0],
                    resource_entry(b"unsupported resource", 2, kind, "future.bin", ""),
                ]
                self.write_resources()
                with self.assertRaises(ValueError):
                    self.prepare()
                self.assertEqual(self.snapshot(), previous)
                self.assert_clean()

    def test_terrain_blocks_and_stream_dependencies_use_the_current_schema(self):
        block = resource_entry(b"terrain block", 2, 20, "terrain/region", "")
        self.entries.append(block)
        self.entries[0]["stream_dependencies"] = [block["guid"]]
        self.write_resources()
        self.prepare()
        parsed = catalog_entries(self.output)
        self.assertEqual(parsed[0]["stream_dependencies"], [block["guid"]])
        self.assertEqual(parsed[0]["dependencies"], [])
        self.assertEqual(parsed[1]["kind"], 20)
        previous = self.snapshot()
        for references in (["90000000-0000-4000-8000-000000000099"],
                           [block["guid"], block["guid"]], [self.entries[0]["guid"]]):
            with self.subTest(references=references):
                self.entries[0]["stream_dependencies"] = references
                self.write_resources()
                with self.assertRaises(ValueError):
                    self.prepare()
                self.assertEqual(self.snapshot(), previous)
                self.assert_clean()

    def test_old_catalog_and_entity_versions_preserve_previous_output(self):
        self.prepare()
        previous = self.snapshot()
        path = self.source / "catalog.bin"
        data = bytearray(path.read_bytes())
        view = catalog.FlatBuffer(data, b"EASC")
        for version in (2, 3):
            with self.subTest(catalog_version=version):
                struct.pack_into("<I", data, view.field(view.root, 0), version)
                path.write_bytes(data)
                with self.assertRaises(ValueError):
                    self.prepare()
                self.assertEqual(self.snapshot(), previous)
                self.assert_clean()

        entry = self.entries[0]
        original = entry["entity"]
        for change_prefix in (True, False):
            with self.subTest(change_prefix=change_prefix):
                entity = bytearray(original)
                if change_prefix:
                    entity[:4] = b"ERS1"
                else:
                    header = catalog.FlatBuffer(entity[8:entry["header_size"]], b"ERSH")
                    struct.pack_into("<I", entity, 8 + header.field(header.root, 2), 1)
                entry["entity"] = bytes(entity)
                self.write_resources()
                with self.assertRaises(ValueError):
                    self.prepare()
                self.assertEqual(self.snapshot(), previous)
                self.assert_clean()

    def test_source_shared_package_preserves_type_bytes_and_range_validation(self):
        config = resource_entry(
            b'{"weapon":"carbine","damage":24}\n', 2, 0, "config/weapons.json", ""
        )
        script = self.entries[0]
        script["path"] = config["path"] = "packs/game"
        config["offset"] = len(script["entity"])
        self.entries.append(config)
        self.write_resources()
        receipt = self.prepare()
        self.assertEqual(receipt, {"revision": "fixture-guid-catalog", "file_count": 2})
        parsed = catalog_entries(self.output)
        self.assertEqual([entry["kind"] for entry in parsed], [1, 0])
        self.assertEqual(parsed[1]["offset"], len(script["entity"]))
        self.assertEqual(
            (self.output / "packs/game").read_bytes(), script["entity"] + config["entity"]
        )
        previous = self.snapshot()
        package = self.source / "packs/game"
        package.write_bytes(package.read_bytes()[:-1])
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

        # Even a matching content hash cannot hide a different type in the JSON entity header.
        entity = bytearray(config["entity"])
        header = catalog.FlatBuffer(entity[8 : config["header_size"]], b"ERSH")
        struct.pack_into("<B", entity, 8 + header.field(header.root, 1), 15)
        config["entity"] = bytes(entity)
        self.write_resources()
        with self.assertRaisesRegex(ValueError, "entity header does not match catalog"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

    def test_all_schema_resource_kinds_are_packaged(self):
        schema = (ROOT / "include/schemas/runtime/asset_catalog.fbs").read_text(encoding="utf-8")
        definition = re.search(r"enum\s+AssetKind\s*:\s*ubyte\s*\{([^}]+)\}", schema)
        self.assertIsNotNone(definition)
        kinds = [name.strip() for name in definition.group(1).split(",")]
        for kind, name in enumerate(kinds):
            module = "scripts/schema-kind.js" if name == "script" else ""
            self.entries.append(
                resource_entry(name.encode(), kind + 2, kind, f"kinds/{name}", module)
            )
        self.write_resources()
        self.prepare()
        packaged = self.output
        parsed = catalog_entries(packaged)
        self.assertEqual([entry["kind"] for entry in parsed[1:]], list(range(len(kinds))))
        for entry in self.entries:
            self.assertEqual((packaged / entry["path"]).read_bytes(), entry["entity"])
        self.assert_clean()

    def test_audio_resource_kind_is_preserved(self):
        audio = resource_entry(b"compiled PCM audio", 2, 7, "audio/room.wav", "")
        self.entries.append(audio)
        self.write_resources()
        self.prepare()
        self.assertEqual((self.output / "gen" / audio["guid"]).read_bytes(), audio["entity"])
        self.assert_clean()

    def test_font_and_ui_resources_preserve_identity_and_dependencies(self):
        font = resource_entry(b"compiled font curves", 2, 11, "fonts/lato.ttf", "")
        ui = resource_entry(b"compiled UI document", 3, 12, "ui/menu.rml", "")
        ui["dependencies"] = [font["guid"]]
        self.entries.extend([font, ui])
        self.write_resources()
        receipt = self.prepare()
        for entry in (font, ui):
            self.assertEqual((self.output / "gen" / entry["guid"]).read_bytes(), entry["entity"])
        self.assertEqual(receipt["file_count"], 4)
        self.assert_clean()

    def test_catalog_missing_does_not_fall_back_to_scanning(self):
        self.prepare()
        previous = self.snapshot()
        (self.project / "cache/catalog.bin").write_bytes((self.source / "catalog.bin").read_bytes())
        (self.source / "catalog.bin").unlink()
        (self.source / "scripts").mkdir()
        (self.source / "scripts/game.js").write_text("legacy source must not ship")
        with self.assertRaisesRegex(ValueError, "asset-builder"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)

    def test_platform_truncation_and_missing_entry_rejected(self):
        self.prepare()
        previous = self.snapshot()
        self.write_resources("macos")
        with self.assertRaisesRegex(ValueError, "android"):
            self.prepare()
        catalog = catalog_fixture(self.entries)
        # flatc may leave trailing alignment padding; truncate required content instead.
        for length in (0, 8, 24, len(catalog) // 2):
            (self.source / "catalog.bin").write_bytes(catalog[:length])
            with self.assertRaises(ValueError):
                self.prepare()
            self.assert_clean()
        self.entries[0]["module"] = "scripts/other.js"
        self.write_resources()
        with self.assertRaisesRegex(ValueError, "scripts/game.js"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)

    def test_missing_carrier_and_bad_range_rejected(self):
        self.prepare()
        previous = self.snapshot()
        path = self.source / self.entries[0]["path"]
        path.unlink()
        with self.assertRaisesRegex(ValueError, "regular file"):
            self.prepare()
        self.write_resources()
        self.entries[0]["offset"] = 1 << 63
        (self.source / "catalog.bin").write_bytes(catalog_fixture(self.entries))
        with self.assertRaisesRegex(ValueError, "location"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)

    def test_symlinks_are_rejected_before_publishing(self):
        self.prepare()
        previous = self.snapshot()
        path = self.source / self.entries[0]["path"]
        target = self.root / "outside"
        target.write_bytes(path.read_bytes())
        path.unlink()
        try:
            path.symlink_to(target)
        except (OSError, NotImplementedError):
            self.skipTest("Current environment cannot create symbolic links")
        with self.assertRaisesRegex(ValueError, "symbolic links"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

    def test_publish_failure_restores_whole_snapshot(self):
        self.prepare()
        previous = self.snapshot()
        self.entries = [resource_entry(b"changed JS")]
        self.write_resources()
        original = PACK.os.replace

        def fail_publish(path, target):
            if Path(path).name == "next":
                raise OSError("fixture publish failure")
            return original(path, target)

        with mock.patch.object(PACK.os, "replace", side_effect=fail_publish):
            with self.assertRaisesRegex(OSError, "fixture publish failure"):
                self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

    def test_whole_snapshot_removes_unreferenced_output_and_preserves_v8(self):
        (self.output / "obsolete").mkdir()
        (self.output / "obsolete/stale.bin").write_bytes(b"previous build")
        self.prepare()
        self.assertEqual(
            set(self.snapshot()),
            {"catalog.bin", "v8/icudtl.dat", "settings/runtime.json", self.entries[0]["path"]},
        )
        self.assertEqual((self.output / "v8/icudtl.dat").read_bytes(), b"ICU data must survive")
        self.assert_clean()

    def test_interruption_after_each_rename_restores_complete_snapshot(self):
        self.prepare()
        previous = self.snapshot()
        self.entries = [resource_entry(b"changed JS")]
        self.write_resources()
        original = PACK.os.replace
        for interrupted_name in ("assets", "next"):
            interrupted = False

            def interrupt(path, target):
                nonlocal interrupted
                result = original(path, target)
                if Path(path).name == interrupted_name and not interrupted:
                    interrupted = True
                    raise KeyboardInterrupt()
                return result

            with self.subTest(after=interrupted_name):
                with mock.patch.object(PACK.os, "replace", side_effect=interrupt):
                    with self.assertRaises(KeyboardInterrupt):
                        self.prepare()
                self.assertEqual(self.snapshot(), previous)
                self.assert_clean()

    def test_failed_rollback_keeps_complete_recovery_snapshot(self):
        self.prepare()
        previous = self.snapshot()
        original = PACK.os.replace

        def failed(path, target):
            if Path(path).name in ("next", "previous"):
                raise OSError("filesystem unavailable")
            return original(path, target)

        with mock.patch.object(PACK.os, "replace", side_effect=failed):
            with self.assertRaisesRegex(ValueError, "previous version preserved"):
                self.prepare()
        backups = list(self.output.parent.glob(".assets-export-*/previous"))
        self.assertEqual(len(backups), 1)
        recovered = {
            path.relative_to(backups[0]).as_posix(): path.read_bytes()
            for path in backups[0].rglob("*")
            if path.is_file()
        }
        self.assertEqual(recovered, previous)
        self.assertFalse((self.output.parent / ".assets-export-lock").exists())

    def test_carriers_cannot_overwrite_preserved_vm_data(self):
        self.prepare()
        previous = self.snapshot()
        self.entries[0]["path"] = "v8/icudtl.dat"
        self.write_resources()
        with self.assertRaisesRegex(ValueError, "gen/ or packs/"):
            self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

    def test_compile_failure_preserves_output(self):
        self.prepare()
        previous = self.snapshot()
        with mock.patch.object(PACK, "compile_catalog", side_effect=ValueError("compilation failed")):
            with self.assertRaisesRegex(ValueError, "compilation failed"):
                self.prepare()
        self.assertEqual(self.snapshot(), previous)
        self.assert_clean()

    def test_unsafe_paths_and_overlapping_outputs_rejected(self):
        for path in (
            "",
            "/file",
            "../file",
            "a/../file",
            "a/./file",
            "a//file",
            "a/",
            "a\\file",
            "C:file",
            "a\0file",
        ):
            with self.assertRaises(ValueError):
                PACK.safe_relative(path)
        for output in (self.project, self.project / "cache/android", self.root):
            with self.assertRaisesRegex(ValueError, "must not contain each other"):
                PACK.prepare(self.project, output)

    def test_manifest_build_uses_receipt_output_without_reading_toml(self):
        subset = self.root / "compiled subset"
        subset.mkdir()
        receipt = {"status": "ok", "targetPlatform": "android", "output": str(subset)}
        with mock.patch.object(
            PACK.subprocess, "run", return_value=mock.Mock(returncode=0, stdout=json.dumps(receipt))
        ) as run:
            output = PACK.compile_catalog(
                self.project, self.root / "builder", Path("settings/android.toml")
            )
        self.assertEqual(output, subset)
        self.assertEqual(run.call_args.args[0][-2:], ["--manifest", "settings/android.toml"])
        self.assertIn("--package", run.call_args.args[0])
        self.assertEqual(
            run.call_args.args[0][run.call_args.args[0].index("--target") + 1], "android"
        )
        receipt["targetPlatform"] = "macos"
        with mock.patch.object(
            PACK.subprocess, "run", return_value=mock.Mock(returncode=0, stdout=json.dumps(receipt))
        ):
            with self.assertRaisesRegex(ValueError, "android"):
                PACK.compile_catalog(self.project, self.root / "builder", "settings/android.toml")

    def test_existing_resource_root_avoids_compilation(self):
        with mock.patch.object(PACK.subprocess, "run") as run:
            receipt = PACK.prepare(self.project, self.output, resource_root=self.source)
        run.assert_not_called()
        self.assertEqual(receipt, {"revision": "fixture-guid-catalog", "file_count": 2})

    def test_failed_builder_preserves_actionable_error(self):
        with mock.patch.object(PACK.subprocess, "run", return_value=mock.Mock(returncode=1)):
            with self.assertRaisesRegex(ValueError, "asset build failed"):
                PACK.compile_catalog(self.project, self.root / "builder")


if __name__ == "__main__":
    unittest.main()
