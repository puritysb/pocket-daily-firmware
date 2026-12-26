import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from simulator import build


class SimulatorBuildTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.env = dict(PATH=os.environ["PATH"], HOME=directory.name, LC_ALL="C",
                        GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_COUNT="1")
        firmware = patch.object(build, "FW", self.root)
        firmware.start()
        self.addCleanup(firmware.stop)

    def test_temporary_dependency_gets_a_branch_without_changing_caller_config(self):
        self.env.update(GIT_CONFIG_KEY_0="test.keep", GIT_CONFIG_VALUE_0="original")
        with patch.dict(os.environ, self.env, clear=True):
            child = build.platformio_environment()
            self.assertEqual(dict(os.environ), self.env)
        init = subprocess.run(["git", "init", "dependency"], cwd=self.root, env=child,
                              check=True, capture_output=True, text=True)
        self.assertNotIn("init.defaultBranch", init.stderr)

        def git(*args):
            return subprocess.check_output(["git", *args], cwd=self.root / "dependency", env=child, text=True).strip()

        self.assertEqual(git("config", "--get", "test.keep"), "original")
        self.assertEqual(git("config", "--get", "init.defaultBranch"), "main")
        self.assertEqual(git("symbolic-ref", "--short", "HEAD"), "main")

    def test_caller_branch_wins(self):
        self.env.update(GIT_CONFIG_KEY_0="init.defaultBranch", GIT_CONFIG_VALUE_0="trunk")
        with patch.dict(os.environ, self.env, clear=True):
            self.assertEqual(build.platformio_environment(), self.env)
