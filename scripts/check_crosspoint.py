#!/usr/bin/env python3
"""Compare a pinned CrossPoint tree with the actual firmware sources. Offline by default."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys

POLICY = Path("scripts/crosspoint.json")
FIRST_RELEASE = "42d58daaabcf469a2e5e1ba871714fb9dcf51d29"
ROOTS = ["src", "lib", "platformio.ini", "freeink-sdk"]
READER = "src/activities/reader/"
MENU = READER + "EpubReaderMenuActivity.cpp"
EPUB = READER + "EpubReaderActivity.cpp"
MANAGER = "src/activities/ActivityManager.cpp"
INPUT = "src/MappedInputManager.cpp"
RULES = {
    "menu": ([MENU], r"items\.push_back\(\s*\{\s*MenuAction::(\w+)"),
    "handler": ([EPUB], r"case\s+EpubReaderMenuActivity::MenuAction::(\w+)\s*:"),
    "setting": (["src/SettingsList.h", "src/SettingsList.cpp"],
                r"(?:SettingInfo::\w+\(\s*|\.nameId\s*=\s*)StrId::STR_(\w+)"),
    "route": (["src/network/CrossPointWebServer.cpp"], r'(?:server->on\(|\{)\s*"([^"]+)"\s*,\s*HTTP_(\w+)'),
    "home": (["src/activities/home/HomeActivity.cpp"], r"HomeMenuItem::(\w+)"),
    "dav": (["src/network/WebDAVHandler.cpp"], r"\bHTTP_([A-Z]+)\b"),
    "option": (["src/CrossPointSettings.h"], r"\b([A-Z][A-Z_0-9]+)\s*=\s*(\d+)\b"),
    "launch": ([MANAGER, "src/pocket_daily/ReaderNavigation.cpp"], r"(?:make_unique|makeUniqueNoThrow)<(\w+Activity)>"),
    "event": (["src/main.cpp", "src/activities/plugins/PluginCatalogActivity.cpp", READER + "ReaderActivity.cpp"],
              r"pluginevents::emit\(\s*pluginevents::Event::(\w+)"),
    "board": (["platformio.ini"], r"^\[env:([a-z0-9_]+)\]"),
}
# File-level comparisons alone miss controls and services dropped in a merge.
PROBES = {
    "hid-host": ("platformio.ini", "${ble_page_turner.build_flags}"),
    "gif": ("lib/Epub/Epub/converters/ImageDecoderFactory.cpp", "GifToFramebufferConverter::supportsFormat"),
    "txt-via-epub": ("lib/Epub/Epub.cpp", "Txt::streamTxtToHtml"),
    "cjk-breaks": ("lib/Epub/Epub/ParsedText.cpp", "CjkBreaks::boundaryAllowsBreak"),
    "lcp": ("platformio.ini", "-DFREEINK_CONTENT_WOLFSSL=1"),
    "dictionary-history": (READER + "DictionaryDefinitionActivity.cpp", "lookup->history"),
    "link-note-title": (READER + "EpubReaderActivity.h", "LinkNoteTitle linkNoteTitle"),
    "damaged-font-message": (EPUB, "STR_FONT_DAMAGED"),
    "sleep-cover-confirm": ("src/activities/util/BmpViewerActivity.cpp", "STR_SET_SLEEP_COVER_CONFIRM"),
    "noto-bold-italic": ("src/main.cpp", "notosans14BoldItalicFont"),
}
# Keep the original menu path even when direct shortcuts are available.
GUARDS = {
    "KOReader headers": ("src/activities/settings/KOReaderSettingsActivity.cpp", r"KOREADER_STORE\.setCustomHeader\("),
    "KOReader server": ("src/activities/settings/KOReaderSettingsActivity.cpp", r"KOREADER_STORE\.setServerType\("),
    "edge": (INPUT, r"wasHomeGesture\(\) const\s*\{[^}]*:\s*wasBottomEdgeUpSwipe\(\)"),
    "home-routing": (MANAGER, r"if\s*\(mappedInput\.wasHomeGesture\(\).{0,350}?goToDefaultHome\(\)"),
    "menu-home": (EPUB, r"case EpubReaderMenuActivity::MenuAction::GO_HOME:\s*\{?\s*activityManager.goToDefaultHome\("),
    "menu-library": (EPUB, r"case EpubReaderMenuActivity::MenuAction::GO_LIBRARY:\s*\{?\s*activityManager.goToLibrary\("),
    "library-entry": (MENU, r"items\.push_back\(\{MenuAction::GO_LIBRARY,"),
    "toolbar": (READER + "ReaderToolbarUi.cpp", r"ExitHome\s*\?\s*tr\(STR_GO_HOME_BUTTON\)\s*:\s*tr\(STR_LIBRARY\)"),
    "touch": (EPUB, r"model.showExitButtons\s*=\s*mappedInput.hasTouch\(\)"),
    "pocket-home": (MANAGER, r"goToDefaultHome\([^)]*\)\s*\{[^}]*STARTUP_POCKET_DAILY\s*&&\s*goToPocketDaily\("),
}


def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()


def commit(ref):
    return git("rev-parse", "--verify", "--end-of-options", ref + "^{commit}")


def sources(ref):
    if ref:
        paths = set(git("ls-tree", "-r", "--name-only", ref, "--", *ROOTS).splitlines())
    else:
        paths = {p for p in git("ls-files", "-co", "--exclude-standard", "--", *ROOTS).splitlines()
                 if Path(p).is_file() or p == "freeink-sdk"}
    selected = {p for files, _ in RULES.values() for p in files} | {p for p, _ in GUARDS.values()}
    selected.update(p for p, _ in PROBES.values())
    result = {}
    for path in sorted(paths & selected):
        data = git("show", f"{ref}:{path}") if ref else Path(path).read_text()
        if path == "platformio.ini":
            data = re.sub(r"(?m)^\s*[;#].*$", "", data)
        result[path] = re.sub(r'("(?:\\.|[^"\\])*")|/\*.*?\*/|//[^\n]*', lambda m: m[1] or " ", data, flags=re.S)
    return paths, result


def inventory(paths, files):
    found = {}
    for group, (names, pattern) in RULES.items():
        for path in names:
            data = files.get(path, "")
            for match in re.finditer(pattern, data, re.M):
                value = ("=" if group == "option" else " ").join(match.groups())
                if group == "board" and (value.endswith("_release") or value.startswith("gh_release")):
                    continue
                found[group + ":" + value] = path
    for path in paths:
        if path.startswith("src/activities/") and path.endswith("Activity.cpp"):
            found["activity:" + Path(path).stem] = path
    for name, (path, token) in PROBES.items():
        text = files.get(path, "")
        # The fork reopens prior headwords to keep only one definition in memory.
        history = name == "dictionary-history" and all(
            fragment in text for fragment in ("history.push_back(", "history.pop_back(", "lookupWord(history.back().word"))
        if token in text or history:
            found["probe:" + name] = path
    return found


def setting_keys(files):
    # Restrict literal keys to the settings registry. Dynamic keys and the
    # separate credential store need dedicated tests.
    return {key for name in RULES["setting"][0]
            for key in re.findall(r'"([a-z][a-zA-Z0-9]+)"', files.get(name, ""))}


def compare(base, local, groups):
    decisions = {}
    for label, group in groups.items():
        if not group["reason"].strip() or not group["items"]:
            raise ValueError("Incomplete decision " + label)
        for key in group["items"]:
            if key in decisions:
                raise ValueError("Duplicate decision " + key)
            decisions[key] = label
    gaps = base.keys() - local.keys()
    return {
        "matched": sorted(base.keys() & local.keys()),
        "extra": sorted(local.keys() - base.keys()),
        "differences": {k: decisions.get(k, "unreviewed") for k in sorted(gaps)},
        "stale": sorted(decisions.keys() - gaps),
    }


def port_delta(previous, ref, divergent, reviews):
    """Find upstream edits that cannot be confirmed by exact file identity."""
    if previous == ref:
        return {}, []
    if git("merge-base", previous, ref) != previous:
        raise ValueError("Release does not descend from previous baseline")
    incoming = git("diff", "--no-renames", "--name-only", previous, ref, "--", *ROOTS).splitlines()
    ids = {line.split("\t", 1)[1]: line.split()[2]
           for line in git("ls-tree", "-r", ref, "--", *ROOTS).splitlines()}
    pending = {path: ids.get(path, "deleted") for path in incoming if path in divergent}
    failures = []
    for path, blob in pending.items():
        review = reviews.get(path, {})
        if review.get("upstream") != blob or not review.get("reason", "").strip():
            failures.append("review incoming change " + path)
    return pending, failures


def audit(ref, local_ref, policy):
    paths, files = sources(ref)
    local_paths, local_files = sources(local_ref)
    base = inventory(paths, files)
    local = inventory(local_paths, local_files)
    result = compare(base, local, policy["decisions"])
    removed = sorted(paths - local_paths)
    result.update(target=ref, product=local_ref or "working tree", head=commit(local_ref or "HEAD"),
                  upstream=base, local=local, counts=dict(Counter(k.split(":")[0] for k in base)),
                  removed=removed, decisions=policy["decisions"],
                  # Builds patch the SDK in place: compare its pinned commit only.
                  changed=git("diff", "--no-renames", "--name-only", "--diff-filter=M",
                              "--ignore-submodules=dirty", ref,
                              *([local_ref] if local_ref else []), "--", *ROOTS).splitlines())
    failures = [k for k, v in result["differences"].items() if v == "unreviewed"]
    failures += ["stale decision " + k for k in result["stale"]]
    failures += ["removed path changed " + p for p in sorted(set(removed) ^ set(policy["removed"]))]
    for name, (path, pattern) in GUARDS.items():
        if not re.search(pattern, local_files.get(path, ""), re.S):
            failures.append("Pocket Daily " + name)
    upstream_keys, local_keys = setting_keys(files), setting_keys(local_files)
    key_gaps = upstream_keys - local_keys
    result["registry"] = {"matched": sorted(upstream_keys & local_keys), "missing": sorted(key_gaps),
                          "extra": sorted(local_keys - upstream_keys)}
    failures += ["registry difference changed " + key for key in sorted(key_gaps ^ set(policy["registry"]))]
    for category in RULES:
        if not result["counts"].get(category):
            failures.append("empty upstream category " + category)
    divergent = set(result["changed"]) | set(removed) | (local_paths - paths)
    previous = policy["baseline"] if ref != policy["baseline"] else policy["previous"]
    if ref == previous and ref != FIRST_RELEASE:
        raise ValueError("Retain the prior release pin for the file review")
    result["previous"] = previous
    result["review_required"], unresolved = port_delta(previous, ref, divergent, policy["reviews"])
    failures.extend(unresolved)
    if ref == policy["baseline"]:
        for path in policy["reviews"].keys() - result["review_required"].keys():
            failures.append("stale file review " + path)
    result["failures"] = failures
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", help="selected release or watch ref")
    parser.add_argument("--product", help="compare a committed branch instead of the working tree")
    parser.add_argument("--report", type=Path, default=Path("build/crosspoint/audit.json"))
    parser.add_argument("--preview", action="store_true", help="report differences without gating")
    args = parser.parse_args()
    policy = json.loads(POLICY.read_text())
    for field in ("baseline", "previous"):
        if not re.fullmatch(r"[0-9a-f]{40}", policy[field]):
            raise ValueError("Pin a full immutable commit for " + field)
    pin = commit(policy["baseline"])
    target = commit(args.target) if args.target else pin
    local = commit(args.product) if args.product else None
    result = audit(target, local, policy)
    errors = result["failures"]
    if target != pin:
        errors.append("unreviewed upstream revision " + target)
    if not args.preview:
        head = local or "HEAD"
        if not local and git("ls-files", "-u"):
            errors.append("unresolved merge")
        merge = Path(git("rev-parse", "--git-path", "MERGE_HEAD"))
        parents = [commit(head)]
        if not local and merge.exists():
            parents.extend(merge.read_text().splitlines())
        if not any(git("merge-base", parent, pin) == pin for parent in parents):
            errors.append("pinned release missing from product history")
        if subprocess.run(["git", "show-ref", "--verify", "--quiet", "refs/remotes/upstream/master"]).returncode == 0:
            on_master = git("merge-base", pin, "refs/remotes/upstream/master") == pin
            stable_tag = (
                git("merge-base", "refs/remotes/upstream/master", pin) == commit("refs/remotes/upstream/master")
                and any(re.fullmatch(r"\d+\.\d+\.\d+", tag) for tag in git("tag", "--points-at", pin).splitlines())
            )
            if not (on_master or stable_tag):
                errors.append("baseline outside upstream/master")
            for parent in parents:
                shared = git("merge-base", parent, "refs/remotes/upstream/master")
                if git("merge-base", shared, pin) != shared:
                    errors.append("new stable ancestor needs review " + shared)
    result["mode"] = "preview" if args.preview else "gate"
    result["passed"] = None if args.preview else not errors
    result["changes_since_pin"] = int(git("rev-list", "--count", pin + ".." + target))
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
    print(f"CrossPoint {result['mode']} {target[:12]}: {len(result['matched'])}/{len(result['upstream'])} source markers, "
          f"{len(result['differences'])} differences, {len(errors)} findings. {args.report}")
    for problem in errors[:15]:
        print(" -", problem)
    return int(bool(errors) and not args.preview)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"CrossPoint audit failed: {error}")
