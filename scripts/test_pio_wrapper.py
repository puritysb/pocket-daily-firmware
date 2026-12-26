import os
from pathlib import Path
import subprocess
import tempfile
import unittest


WRAPPER = Path(__file__).resolve().with_name("pio.sh")


class PlatformIOGitTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        # Use the wrapper's executable override to exercise real Git without
        # installing a package or inheriting the developer's branch settings.
        self.env = dict(PATH=os.environ["PATH"], HOME=directory.name, LC_ALL="C",
                        GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=str(self.root / ".gitconfig"),
                        PLATFORMIO_BIN="git")

    def git(self, *args):
        return subprocess.run([WRAPPER, *args], cwd=self.root, env=self.env,
                              check=True, capture_output=True, text=True)

    def test_dependency_initialization_needs_no_user_config(self):
        init = self.git("init", "temporary dependency")
        self.assertNotIn("init.defaultBranch", init.stderr)
        self.assertEqual(self.git("-C", "temporary dependency", "symbolic-ref", "--short", "HEAD").stdout.strip(),
                         "main")
        self.assertFalse((self.root / ".gitconfig").exists())

    def test_preserves_other_command_scope_options(self):
        self.env.update(GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="test.keep", GIT_CONFIG_VALUE_0="original")
        self.assertEqual(self.git("config", "--get", "test.keep").stdout.strip(), "original")
        self.assertEqual(self.git("config", "--get", "init.defaultBranch").stdout.strip(), "main")

    def test_caller_branch_wins(self):
        self.env.update(GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="init.defaultBranch", GIT_CONFIG_VALUE_0="trunk")
        self.assertEqual(self.git("config", "--get-all", "init.defaultBranch").stdout.splitlines(), ["trunk"])

    def test_persistent_preference_is_respected_and_unchanged(self):
        settings = self.root / ".gitconfig"
        initial = "[init]\n\tdefaultBranch = custom\n"
        settings.write_text(initial)
        self.git("init", "checkout")
        self.assertEqual(self.git("-C", "checkout", "symbolic-ref", "--short", "HEAD").stdout.strip(), "custom")
        self.assertEqual(settings.read_text(), initial)
