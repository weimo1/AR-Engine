"""Exercise autorun file selection against a real Git index on Windows and Linux."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).parents[1]))
import autorun


class FormatSelectionTests(unittest.TestCase):
    def test_line_ending_refresh_does_not_format_unchanged_sources(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(autorun, "ROOT", Path(folder)):
            def git(*args):
                return subprocess.check_output(["git", *args], cwd=folder)

            git("init", "-q")
            git("config", "core.autocrlf", "true")
            engine = Path(folder) / "engine"
            engine.mkdir()
            (Path(folder) / ".gitattributes").write_bytes(b"* text=auto eol=lf\n")
            untouched = engine / "untouched.cpp"
            untouched.write_bytes(b"int  untouched;\r\n")
            changed = engine / "two words.h"
            changed.write_bytes(b"int  old;\n")
            git("add", ".")
            git("-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "-qm", "fixture")
            untouched.write_bytes(b"int  untouched;\n")
            self.assertEqual(git("diff", "HEAD"), b"")
            changed.write_bytes(b"int  changed;\n")
            (engine / "new.cpp").write_bytes(b"int  added;\n")
            self.assertEqual(autorun.format_candidates(),
                             ["engine/new.cpp", "engine/two words.h"])
            git("add", "engine/two words.h")
            git("mv", "engine/two words.h", "engine/renamed file.h")
            self.assertEqual(autorun.format_candidates(),
                             ["engine/new.cpp", "engine/renamed file.h"])
