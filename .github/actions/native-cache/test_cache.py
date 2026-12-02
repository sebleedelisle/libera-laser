"""Verify that native caches cannot hide changed source or stale build identity."""

import importlib.util
import os
from pathlib import Path
import shutil
import tempfile
import tarfile
import unittest
from unittest import mock


def load(name):
    path = Path(__file__).resolve().parent / "cache.py"
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


cache = load("native_cache")
artifact = load("native_cache_artifact")


class BuildInputTests(unittest.TestCase):
    def test_release_cache_retains_directories_and_internal_product_links(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            outputs = root / "DerivedData"
            empty = outputs / "empty-build-directory"
            empty.mkdir(parents=True)
            product = outputs / "product"
            product.write_bytes(b"compiled app")
            alias = outputs / "alias"
            try:
                alias.symlink_to("product")
            except OSError:
                self.skipTest("This runner does not permit symbolic links")
            timestamp = 1_600_000_000_123_456_789
            for path in (empty, outputs):
                os.utime(path, ns=(timestamp, timestamp))
            expected = {path.relative_to(root): path.stat().st_mtime_ns for path in (empty, outputs)}
            archive = root / "cache.tar.gz"
            artifact.pack(archive, root, [outputs])
            shutil.rmtree(outputs)
            artifact.unpack(archive, root, [outputs])
            self.assertTrue(empty.is_dir())
            self.assertTrue(alias.is_symlink())
            self.assertEqual(alias.read_bytes(), b"compiled app")
            for relative, mtime in expected.items():
                self.assertEqual((root / relative).stat().st_mtime_ns, mtime)
            # Windows does not expose utime(..., follow_symlinks=False).
            shutil.rmtree(outputs)
            with mock.patch.object(artifact.os, "supports_follow_symlinks", set()):
                artifact.unpack(archive, root, [outputs])
            self.assertEqual(alias.read_bytes(), b"compiled app")
            with tarfile.open(archive, "w:gz") as invalid:
                member = tarfile.TarInfo("DerivedData/unsafe")
                member.type = tarfile.SYMTYPE
                member.linkname = "../outside"
                invalid.addfile(member)
            with self.assertRaises(ValueError):
                artifact.unpack(archive, root, [outputs])
            self.assertFalse((outputs / "unsafe").is_symlink())

    def test_release_cache_reads_validated_legacy_hard_links(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            outputs = root / "obj"
            outputs.mkdir()
            source = outputs / "original.lib"
            alias = outputs / "alias.lib"
            source.write_bytes(b"Rust library")
            os.link(source, alias)
            archive = root / "legacy.tar.gz"
            with tarfile.open(archive, "w:gz") as legacy:
                legacy.add(source, arcname="obj/original.lib")
                legacy.add(alias, arcname="obj/alias.lib")
            with tarfile.open(archive, "r:gz") as legacy:
                self.assertTrue(any(member.islnk() for member in legacy))
            source.unlink()
            alias.unlink()
            artifact.unpack(archive, root, [outputs])
            self.assertEqual(alias.read_bytes(), b"Rust library")
            with tarfile.open(archive, "w:gz") as invalid:
                member = tarfile.TarInfo("obj/unsafe.lib")
                member.type = tarfile.LNKTYPE
                member.linkname = "outside.lib"
                invalid.addfile(member)
            with self.assertRaises(ValueError):
                artifact.unpack(archive, root, [outputs])
            self.assertFalse((outputs / "unsafe.lib").exists())

    def test_new_optional_header_invalidates_unchanged_source(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "source.cpp"
            source.write_text('#if __has_include("optional.h")\n#include "optional.h"\n#endif\n')
            manifest = root / "inputs.json"
            cache.save(manifest, [("source.cpp", source)])
            header = root / "optional.h"
            header.write_text("// Newly available include")
            cache.restore(manifest, [("source.cpp", source), ("optional.h", header)])
            self.assertGreater(source.stat().st_mtime_ns, manifest.stat().st_mtime_ns)

    def test_release_cache_preserves_object_timestamps_and_rejects_other_paths(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            outputs = root / "repo/obj"
            outputs.mkdir(parents=True)
            object_file = outputs / "source.o"
            object_file.write_bytes(b"compiled object")
            timestamp = 1_600_000_000_123_456_789
            os.utime(object_file, ns=(timestamp, timestamp))
            timestamp = object_file.stat().st_mtime_ns
            archive = root / "cache.tar.gz"
            artifact.pack(archive, root, [outputs])
            object_file.unlink()
            artifact.unpack(archive, root, [outputs])
            self.assertEqual(object_file.read_bytes(), b"compiled object")
            self.assertEqual(object_file.stat().st_mtime_ns, timestamp)
            with tarfile.open(archive, "w:gz") as invalid:
                member = tarfile.TarInfo("repo/obj/../../outside.cpp")
                member.size = 0
                invalid.addfile(member)
            with self.assertRaises(ValueError):
                artifact.unpack(archive, root, [outputs])
            self.assertFalse((root / "outside.cpp").exists())

    def test_unchanged_inputs_reuse_timestamps_but_changed_and_new_inputs_rebuild(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "source.cpp"
            header = root / "header.h"
            source.write_text("before")
            header.write_text("same")
            old = 1_600_000_000_000_000_000
            for path in (source, header):
                os.utime(path, ns=(old, old))
            manifest = root / "inputs.json"
            cache.save(manifest, [("source", source), ("header", header)])
            # Equal length and old mtime must not disguise a content change.
            source.write_text("after!")
            os.utime(source, ns=(old, old))
            header.touch()
            added = root / "new.h"
            added.write_text("new")
            os.utime(added, ns=(old, old))
            cache.restore(manifest, [("source", source), ("header", header), ("added", added)])
            self.assertEqual(header.stat().st_mtime_ns, old)
            self.assertGreater(source.stat().st_mtime_ns, manifest.stat().st_mtime_ns)
            self.assertGreater(added.stat().st_mtime_ns, manifest.stat().st_mtime_ns)



if __name__ == "__main__":
    unittest.main()
