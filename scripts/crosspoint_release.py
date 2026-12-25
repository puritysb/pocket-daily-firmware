"""Resolve only published CrossPoint releases, including tags made ahead of master."""
import json
import re
import subprocess
import sys

REPO = "crosspoint-reader/crosspoint-reader"
TAG = re.compile(r"[0-9]+\.[0-9]+\.[0-9]+")


def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()


def resolve(ref):
    # Do not rely on the local tag namespace, shared with the product remote.
    requested_commit = None
    endpoint = "latest" if not ref else "tags/" + ref
    if ref and not TAG.fullmatch(ref):
        if not re.fullmatch(r"[0-9a-f]{7,40}", ref):
            raise ValueError("Expected a release tag or commit")
        requested_commit = git("rev-parse", "--verify", ref + "^{commit}")
        candidates = [tag for tag in git("tag", "--points-at", requested_commit).splitlines() if TAG.fullmatch(tag)]
        if len(candidates) != 1:
            raise ValueError("Commit needs exactly one published release tag")
        endpoint = "tags/" + candidates[0]
    doc = json.loads(subprocess.check_output(["gh", "api", f"repos/{REPO}/releases/{endpoint}"]))
    tag = doc["tag_name"]
    if (not TAG.fullmatch(tag) or doc["draft"] is not False or doc["prerelease"] is not False
            or not doc["published_at"] or (ref and endpoint != "tags/" + tag)):
        raise ValueError("Not a published stable CrossPoint release")
    git("fetch", "--no-tags", "upstream", f"refs/tags/{tag}:refs/tags/{tag}")
    target = git("rev-parse", "--verify", f"refs/tags/{tag}^{{commit}}")
    published = subprocess.check_output(["gh", "api", f"repos/{REPO}/commits/{tag}", "--jq", ".sha"],
                                        text=True).strip()
    if target != published:
        raise ValueError("Fetched tag does not match the GitHub release commit")
    if requested_commit and target != requested_commit:
        raise ValueError("Release commit mismatch")
    for branch in ("upstream/master", "upstream/develop"):
        if subprocess.run(["git", "merge-base", "--is-ancestor", target, branch],
                          stderr=subprocess.DEVNULL).returncode == 0:
            return target
    raise ValueError("Release is outside the fetched master and develop branches")


if __name__ == "__main__":
    try:
        print(resolve(sys.argv[1]))
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"CrossPoint release resolution failed: {error}")
