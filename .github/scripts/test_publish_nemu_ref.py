"""Exercise release installation in a private directory without NEMU or NFS."""

import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import publish_nemu_ref as ref


class PublishTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.root = root / "releases"
        self.root.mkdir()
        self.dest = self.root / "r1"
        self.bundle = root / "bundle"
        self.recipe = root / "recipe"
        self.recipe.mkdir()
        (self.recipe / "lock.json").write_text(json.dumps({
            "release": "r1", "variants": ["h"],
        }))
        (self.recipe / "resolve.py").write_text("import sys\nsys.exit(0)")
        variant = root / "build" / "h"
        variant.mkdir(parents=True)
        for name in ref.FILES:
            (variant / name).write_text('{"register_size": 1376}')
        (variant / "build.log").touch()
        self.sha = ref.package(self.recipe, variant.parent, self.bundle)
        probe = patch.object(ref.subprocess, "check_output", return_value="1376")
        self.probe = probe.start()
        self.addCleanup(probe.stop)

    def test_retry_and_conflict(self):
        ref.install(self.bundle, self.root, self.sha)
        self.assertFalse((self.dest / "h/build.log").exists())
        self.assertEqual((self.dest / "h" / ref.SO).stat().st_mode & 0o777, 0o755)
        ref.install(self.bundle, self.root, self.sha)
        header = self.dest / "h" / (ref.SO + ".autoconf.h")
        header.write_text("different")
        with self.assertRaises(ValueError):
            ref.install(self.bundle, self.root, self.sha)
        self.assertEqual(header.read_text(), "different")

    def test_tamper_before_probe(self):
        (self.bundle / "recipe/resolve.py").write_text("raise SystemExit(1)")
        with self.assertRaises(ValueError):
            ref.install(self.bundle, self.root, self.sha)
        self.probe.assert_not_called()
        self.assertFalse(self.dest.exists())

    def test_staging_failure(self):
        (self.bundle / "recipe/resolve.py").write_text("raise SystemExit(1)")
        with self.assertRaises(ref.subprocess.CalledProcessError):
            ref.install(self.bundle, self.root, ref.digest(self.bundle))
        self.assertEqual(list(self.root.iterdir()), [])

    def test_unsafe_paths(self):
        self.dest.symlink_to(self.bundle)
        with self.assertRaises(ValueError):
            ref.install(self.bundle, self.root, self.sha)
        (self.recipe / "lock.json").write_text(json.dumps({
            "release": "../r1", "variants": {"h": {}},
        }))
        with self.assertRaises(ValueError):
            ref.read_lock(self.recipe)


if __name__ == "__main__":
    unittest.main()
