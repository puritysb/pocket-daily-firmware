"""Exercise sync safety with real temporary repositories, without network access."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).with_name("sync-upstream.sh").resolve()


class SyncUpstreamTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.upstream = self.root / "upstream"
        self.work = self.root / "work"
        self.env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
                        GIT_AUTHOR_NAME="Test", GIT_AUTHOR_EMAIL="test@example.invalid",
                        GIT_COMMITTER_NAME="Test", GIT_COMMITTER_EMAIL="test@example.invalid")
        self.git(self.root, "init", "-b", "master", str(self.upstream))
        self.commit(self.upstream, "reader.txt", "base\n")
        self.base = self.git(self.upstream, "rev-parse", "HEAD").strip()
        self.git(self.root, "clone", str(self.upstream), str(self.work))
        self.git(self.work, "remote", "rename", "origin", "upstream")
        self.git(self.work, "branch", "main")
        self.git(self.work, "switch", "-c", "feature/integration")
        (self.work / "scripts").mkdir()
        self.commit(self.work, "scripts/check_crosspoint.py",
                    'import sys\nprint("AUDIT", *sys.argv[1:])\n')
        self.commit(self.work, "scripts/ci_local.sh", 'echo "PORT=$CROSSPOINT_PORT"\n')
        self.commit(self.work, "pocket.txt", "product\n")
        self.head = self.git(self.work, "rev-parse", "HEAD").strip()
        self.commit(self.upstream, "reader.txt", "upstream\n")
        self.target = self.git(self.upstream, "rev-parse", "HEAD").strip()
        self.git(self.upstream, "tag", "2.0.0")
        gh = self.root / "gh"
        gh.write_text("""#!/bin/sh
tag=${2##*/}
case "$2" in
  */commits/*)
    if [ -n "$MISMATCH" ]; then echo "$MISMATCH"; else git rev-parse "refs/tags/$tag^{commit}"; fi
    exit ;;
esac
if [ "$tag" = latest ]; then tag=${LATEST:-2.0.0}; fi
echo '{"tag_name":"'"$tag"'","draft":'${DRAFT:-false}',"prerelease":'${PREVIEW:-false}',"published_at":"2026-12-15"}'
""")
        gh.chmod(0o755)
        self.env["PATH"] = str(self.root) + os.pathsep + self.env["PATH"]

    def git(self, cwd, *args):
        return subprocess.check_output(["git", *args], cwd=cwd, env=self.env,
                                       text=True, stderr=subprocess.STDOUT)

    def commit(self, cwd, name, data):
        (cwd / name).write_text(data)
        self.git(cwd, "add", name)
        self.git(cwd, "commit", "-m", "test: fixture")

    def sync(self, *args):
        return subprocess.run(["bash", str(SCRIPT), *args], cwd=self.work, env=self.env,
                              text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def assertUnchanged(self):
        self.assertEqual(self.git(self.work, "rev-parse", "HEAD").strip(), self.head)
        self.assertEqual(self.git(self.work, "rev-parse", "main").strip(), self.base)
        self.assertEqual(self.git(self.work, "branch", "--show-current").strip(), "feature/integration")

    def test_merge_pins_input_without_committing_or_moving_main(self):
        self.commit(self.upstream, "later.txt", "later release\n")
        result = self.sync("--branch", "feature/integration", "--ref", self.target)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertUnchanged()
        self.assertEqual(self.git(self.work, "rev-parse", "MERGE_HEAD").strip(), self.target)
        self.assertEqual((self.work / "reader.txt").read_text(), "upstream\n")
        self.assertEqual((self.work / "pocket.txt").read_text(), "product\n")
        self.assertFalse((self.work / "later.txt").exists())

    def test_gate_failure_stops_before_build(self):
        (self.work / "scripts/check_crosspoint.py").write_text("raise SystemExit(7)\n")
        result = self.sync("--verify", "--ref", self.target)
        self.assertEqual(result.returncode, 7, result.stdout)
        self.assertNotIn("PORT=1", result.stdout)
        self.assertUnchanged()

    def test_check_other_branch_uses_its_committed_tree(self):
        result = self.sync("--check", "--branch", "main")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("--preview --product main", result.stdout)
        self.assertUnchanged()

    def test_verify_selects_port_suite(self):
        result = self.sync("--verify", "--ref", self.target)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("AUDIT --target " + self.target, result.stdout)
        self.assertNotIn("--preview", result.stdout)
        self.assertIn("PORT=1", result.stdout)
        self.assertUnchanged()

    def test_check_does_not_change_dirty_files(self):
        (self.work / "reader.txt").write_text("user work\n")
        result = self.sync("--check")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertUnchanged()
        self.assertEqual((self.work / "reader.txt").read_text(), "user work\n")
        self.assertFalse((self.work / ".git/MERGE_HEAD").exists())

    def test_check_distinguishes_stable_from_development_ancestry(self):
        self.git(self.upstream, "switch", "-c", "develop")
        self.commit(self.upstream, "preview.txt", "prerelease feature\n")
        development = self.git(self.upstream, "rev-parse", "HEAD").strip()
        result = self.sync("--check")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn(f"1 upstream ancestry commits; target {self.target}", result.stdout)
        self.assertIn("Development watch only: 2 commits absent", result.stdout)
        self.assertIn(f"target {development}", result.stdout)
        self.assertIn("not a missing-fixes count", result.stdout)
        self.assertFalse((self.work / "preview.txt").exists())
        self.assertUnchanged()
        # Reporting a development ref must not make it eligible for integration.
        rejected = self.sync("--ref", development)
        self.assertNotEqual(rejected.returncode, 0, rejected.stdout)
        self.assertIn("published release tag", rejected.stdout)
        self.assertUnchanged()

    def test_check_reports_unavailable_development_branch(self):
        result = self.sync("--check")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("Development watch unavailable", result.stdout)
        self.assertUnchanged()

    def test_stable_up_to_date_does_not_hide_development_changes(self):
        self.git(self.work, "fetch", "upstream")
        self.git(self.work, "merge", "--no-edit", self.target)
        self.head = self.git(self.work, "rev-parse", "HEAD").strip()
        self.git(self.upstream, "switch", "-c", "develop")
        self.commit(self.upstream, "preview.txt", "prerelease feature\n")
        result = self.sync("--check")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("build/crosspoint/stable.json --preview", result.stdout)
        self.assertIn("build/crosspoint/develop.json --preview", result.stdout)
        self.assertIn("0 upstream ancestry commits", result.stdout)
        self.assertIn("Development watch only: 1 commits absent", result.stdout)
        self.assertUnchanged()

    def test_published_release_on_develop_ahead_of_master(self):
        self.git(self.upstream, "switch", "-c", "develop")
        self.commit(self.upstream, "reader.txt", "released\n")
        sha = self.git(self.upstream, "rev-parse", "HEAD").strip()
        self.git(self.upstream, "tag", "-a", "2.1.0", "-m", "release")
        self.commit(self.upstream, "next.txt", "unreleased\n")
        self.env["LATEST"] = "2.1.0"
        for args in [("--check",), ("--dry-run", "--ref", "2.1.0"), ("--verify", "--ref", sha)]:
            result = self.sync(*args)
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertIn("target " + sha, result.stdout)
        self.env["PREVIEW"] = "true"
        self.assertNotEqual(self.sync("--ref", "2.1.0").returncode, 0)
        self.assertUnchanged()
        self.assertFalse((self.work / ".git/MERGE_HEAD").exists())

    def test_rejects_draft_and_mismatched_commit_before_merge(self):
        for flag, value, message in [("DRAFT", "true", "Not a published stable"),
                                     ("MISMATCH", self.base, "does not match")]:
            with self.subTest(flag=flag):
                self.env[flag] = value
                result = self.sync("--ref", "2.0.0")
                del self.env[flag]
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stdout)
                self.assertUnchanged()
                self.assertFalse((self.work / ".git/MERGE_HEAD").exists())

    def test_wrong_branch_does_not_checkout(self):
        result = self.sync("--branch", "main", "--ref", self.target)
        self.assertNotEqual(result.returncode, 0)
        self.assertUnchanged()

    def test_dirty_worktree_is_rejected(self):
        (self.work / "user.txt").write_text("untracked work\n")
        self.assertNotEqual(self.sync("--ref", self.target).returncode, 0)
        self.assertUnchanged()
        self.assertEqual((self.work / "user.txt").read_text(), "untracked work\n")

    def test_unknown_arguments_are_rejected(self):
        for args in [("--branxh", "main"), ("--ref",), ("--check", "--dry-run")]:
            with self.subTest(args=args):
                self.assertEqual(self.sync(*args).returncode, 2)
        self.assertUnchanged()

    def test_nonstable_ref_is_rejected(self):
        result = self.sync("--ref", self.head)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("published release tag", result.stdout)
        self.assertUnchanged()

    def test_integration_requires_an_explicit_release_ref(self):
        for args in [(), ("--dry-run",)]:
            with self.subTest(args=args):
                result = self.sync(*args)
                self.assertEqual(result.returncode, 2, result.stdout)
                self.assertIn("verified CrossPoint release tag", result.stdout)
        self.assertUnchanged()
        self.assertFalse((self.work / ".git/MERGE_HEAD").exists())

    def test_dry_run_reports_conflicts_without_touching_index(self):
        self.commit(self.work, "reader.txt", "product reader\n")
        self.head = self.git(self.work, "rev-parse", "HEAD").strip()
        result = self.sync("--dry-run", "--ref", self.target)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("reader.txt", result.stdout)
        self.assertUnchanged()
        self.assertEqual(self.git(self.work, "status", "--porcelain"), "")
        self.assertFalse((self.work / ".git/MERGE_HEAD").exists())

    def test_conflicted_merge_preserves_merge_state(self):
        self.commit(self.work, "reader.txt", "product reader\n")
        self.head = self.git(self.work, "rev-parse", "HEAD").strip()
        result = self.sync("--ref", self.target)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertUnchanged()
        self.assertEqual(self.git(self.work, "rev-parse", "MERGE_HEAD").strip(), self.target)
        self.assertIn("<<<<<<<", (self.work / "reader.txt").read_text())


if __name__ == "__main__":
    unittest.main()
