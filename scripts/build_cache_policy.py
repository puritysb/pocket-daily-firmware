"""
PlatformIO pre-build script for the shared build cache (`build_cache_dir`).
The standalone retention command previews old task directories under `build/`.

SCons never evicts its cache. Object files are worth caching, but the linked
image changes with every source edit and is never reused, while
firmware.elf alone is about 80 MB with debug information. Keep the link
outputs out of the cache and prune the oldest entries once the cache exceeds
CACHE_LIMIT_BYTES. A pruned entry only costs a recompilation.

The retention preview selects dated work directories and developer pipeline runs
whose newest file is older than TASK_KEEP_DAYS. Review the candidates against
active work and release evidence before using --apply. Explicit deletion runs
at most once a day per build root and writes build/task-retention-log.jsonl.
"""

import json
import os
import re
import shutil
import sys
import time

CACHE_LIMIT_BYTES = 4 * 1024 ** 3
CACHE_TARGET_BYTES = 3 * 1024 ** 3
LINK_OUTPUT_SUFFIXES = ('.elf', '.bin', '.map')

TASK_KEEP_DAYS = 14
TASK_CHECK_SECONDS = 24 * 60 * 60
TASK_MARKER = '.task-retention-last-run'
TASK_LOG = 'task-retention-log.jsonl'
DEV_PIPELINE_RUNS = 'dev-pipeline-runs'
# release-candidate-20261025, x3-open-logo-20261121-104841, library-cover-2026-11-22
DATED_TASK_DIR = re.compile(r'(^|-)20\d{2}-?\d{2}-?\d{2}(-\d{6})?$')
# 20261122T044709-ae8909
DEV_PIPELINE_RUN_DIR = re.compile(r'^\d{8}T\d{6}-[0-9a-f]+$')


def cache_entries(cache_dir):
    entries = []
    for root, _, files in os.walk(cache_dir):
        for name in files:
            # SCons keeps its signature database and config at the top level.
            if root == cache_dir:
                continue
            path = os.path.join(root, name)
            try:
                stat = os.stat(path)
            except OSError:
                continue
            entries.append((stat.st_mtime, stat.st_size, path))
    return entries


def prune(cache_dir, limit=CACHE_LIMIT_BYTES, target=CACHE_TARGET_BYTES):
    """Delete the oldest entries when the cache exceeds limit. Return bytes freed."""
    entries = cache_entries(cache_dir)
    total = sum(size for _, size, _ in entries)
    if total <= limit:
        return 0
    freed = 0
    for _, size, path in sorted(entries):
        if total - freed <= target:
            break
        try:
            os.remove(path)
        except OSError:
            continue
        freed += size
    return freed


def newest_mtime(path):
    newest = os.lstat(path).st_mtime
    for root, dirs, files in os.walk(path):
        for name in dirs + files:
            try:
                newest = max(newest, os.lstat(os.path.join(root, name)).st_mtime)
            except OSError:
                continue
    return newest


def allocated_bytes(path):
    total = 0
    for root, _, files in os.walk(path):
        for name in files:
            try:
                total += os.lstat(os.path.join(root, name)).st_blocks * 512
            except OSError:
                continue
    return total


def stale_task_dirs(build_root, keep_days=TASK_KEEP_DAYS, now=None, exclude=()):
    """Return the dated task dirs and dev-pipeline runs whose newest file is older than keep_days."""
    now = time.time() if now is None else now
    cutoff = now - keep_days * 86400
    excluded = {os.path.abspath(path) for path in exclude}

    def stale(path):
        if os.path.abspath(path) in excluded:
            return False
        try:
            return newest_mtime(path) < cutoff
        except OSError:
            return False

    found = []
    try:
        entries = sorted(os.listdir(build_root))
    except OSError:
        return found
    for name in entries:
        path = os.path.join(build_root, name)
        if os.path.islink(path) or not os.path.isdir(path):
            continue
        if name == DEV_PIPELINE_RUNS:
            try:
                runs = sorted(os.listdir(path))
            except OSError:
                continue
            for run in runs:
                run_path = os.path.join(path, run)
                if (DEV_PIPELINE_RUN_DIR.match(run) and os.path.isdir(run_path)
                        and not os.path.islink(run_path) and stale(run_path)):
                    found.append(run_path)
        elif DATED_TASK_DIR.search(name) and stale(path):
            found.append(path)
    return found


def prune_task_dirs(build_root, keep_days=TASK_KEEP_DAYS, now=None, dry_run=False, exclude=()):
    """Delete stale task dirs. Return [{'path', 'bytes', 'deleted', ['error']}] per candidate."""
    removed = []
    for path in stale_task_dirs(build_root, keep_days, now, exclude):
        entry = {'path': os.path.relpath(path, build_root), 'bytes': allocated_bytes(path), 'deleted': False}
        if not dry_run:
            try:
                shutil.rmtree(path)
                entry['deleted'] = True
            except OSError as error:
                entry['error'] = str(error)
        removed.append(entry)
    return removed


def apply_task_retention(build_root, build_dir=None, keep_days=TASK_KEEP_DAYS, now=None, dry_run=False, exclude=()):
    """Run the task-dir retention at most once a day per build root. Return the candidate entries."""
    if not os.path.isdir(build_root):
        return []
    now = time.time() if now is None else now
    marker = os.path.join(build_root, TASK_MARKER)
    if not dry_run:
        try:
            if now - os.stat(marker).st_mtime < TASK_CHECK_SECONDS:
                return []
        except OSError:
            pass
    # Never delete the directory being built or any of its ancestors, nor caller-excluded paths.
    exclude = list(exclude)
    if build_dir:
        root, current = os.path.abspath(build_root), os.path.abspath(build_dir)
        while current.startswith(root + os.sep) and current != root:
            exclude.append(current)
            current = os.path.dirname(current)
    removed = prune_task_dirs(build_root, keep_days, now, dry_run, exclude)
    if dry_run:
        return removed
    with open(os.path.join(build_root, TASK_LOG), 'a') as log:
        for entry in removed:
            log.write(json.dumps(dict(entry, keep_days=keep_days, at=time.strftime('%Y-%m-%dT%H:%M:%S'))) + '\n')
    with open(marker, 'w'):
        pass
    deleted = sum(1 for entry in removed if entry['deleted'])
    if deleted:
        print(f'Build task dirs pruned: {deleted} dir(s) older than {keep_days} days removed')
    return removed


def apply(env):
    build_dir = env.subst('$BUILD_DIR')
    # Pre-scripts run before the espressif32 builder renames "program".
    program = env.subst('$PROGNAME')
    if program == 'program':
        program = 'firmware'
    env.NoCache([os.path.join(build_dir, program + suffix) for suffix in LINK_OUTPUT_SUFFIXES])

    cache_dir = env.subst('$BUILD_CACHE_DIR')
    if cache_dir and os.path.isdir(cache_dir):
        freed = prune(cache_dir)
        if freed:
            print(f'Build cache pruned: {freed / 1024 ** 2:.0f} MB of oldest entries removed')


def self_test():
    import tempfile
    with tempfile.TemporaryDirectory() as directory:
        os.makedirs(os.path.join(directory, 'aa'))
        open(os.path.join(directory, 'config'), 'w').close()
        for index in range(4):
            path = os.path.join(directory, 'aa', str(index))
            with open(path, 'wb') as entry:
                entry.write(b'x' * 100)
            os.utime(path, (index, index))
        assert prune(directory, limit=1000, target=500) == 0
        assert prune(directory, limit=300, target=200) == 200
        assert sorted(os.listdir(os.path.join(directory, 'aa'))) == ['2', '3']
        assert os.path.exists(os.path.join(directory, 'config'))

    with tempfile.TemporaryDirectory() as project:
        build_root = os.path.join(project, 'build')
        now = time.time()

        def make(relative, age_days):
            path = os.path.join(build_root, relative)
            os.makedirs(path)
            stamp = now - age_days * 86400
            with open(os.path.join(path, 'x'), 'w') as marker_file:
                marker_file.write('x')
            for touched in (path, os.path.join(path, 'x')):
                os.utime(touched, (stamp, stamp))
            return path

        stale = [
            make('release-old-20261001', 20),
            make('library-cover-2026-11-22', 20),
            make('x3-open-logo-20261121-104841', 20),
            make('dev-pipeline-runs/20261101T000000-abc123', 20),
        ]
        kept = [
            make('release-new-20261127', 1),
            make('dev-pipeline-runs/20261127T000000-def456', 1),
            make('ble-standby', 20),
            make('fixture-undated', 20),
            make('excluded-20261001', 20),
            make('current-run-20261001', 20),
        ]
        with open(os.path.join(build_root, 'dev-pipeline-runs', 'README.txt'), 'w') as readme:
            readme.write('not a run')

        current_run = os.path.join(build_root, 'current-run-20261001')
        exclude = [current_run, os.path.join(build_root, 'excluded-20261001')]
        planned = apply_task_retention(build_root, now=now, dry_run=True, exclude=exclude)
        assert sorted(entry['path'] for entry in planned) == sorted(os.path.relpath(p, build_root) for p in stale)
        assert all(os.path.isdir(path) for path in stale)  # dry run deleted nothing

        removed = apply_task_retention(build_root, build_dir=current_run, now=now, exclude=exclude)
        assert [entry['deleted'] for entry in removed] == [True] * 4
        assert not any(os.path.exists(path) for path in stale)
        assert all(os.path.isdir(path) for path in kept)
        assert os.path.exists(os.path.join(build_root, 'dev-pipeline-runs', 'README.txt'))
        with open(os.path.join(build_root, TASK_LOG)) as log:
            assert len(log.read().splitlines()) == 4
        assert os.path.exists(os.path.join(build_root, TASK_MARKER))

        assert apply_task_retention(build_root, now=now, exclude=exclude) == []  # not due within a day
        assert apply_task_retention(build_root, now=now + TASK_CHECK_SECONDS, exclude=exclude) == []  # due, nothing left

        class FakeEnv:
            def __init__(self):
                self.build_dir = os.path.join(build_root, 'dev-pipeline-runs', '20261128T000000-cur')
                os.makedirs(self.build_dir)

            def subst(self, value):
                return {
                    '$BUILD_DIR': self.build_dir,
                    '$PROGNAME': 'firmware',
                    '$BUILD_CACHE_DIR': '',
                }[value]

            def NoCache(self, paths):
                pass

        stale_run = make('dev-pipeline-runs/20261101T000000-abc456', 20)
        os.remove(os.path.join(build_root, TASK_MARKER))
        apply(FakeEnv())
        assert os.path.isdir(stale_run)
        assert not os.path.exists(os.path.join(build_root, TASK_MARKER))

    print('self-test ok')


if '--self-test' in sys.argv:
    self_test()
    raise SystemExit(0)

if '--retention' in sys.argv:
    import argparse
    parser = argparse.ArgumentParser(description='Prune stale task directories under build/ (dry run unless --apply).')
    parser.add_argument('--build-root', default=os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'build'))
    parser.add_argument('--keep-days', type=int, default=TASK_KEEP_DAYS)
    parser.add_argument('--apply', action='store_true', help='delete; default only lists')
    args = parser.parse_args([arg for arg in sys.argv[1:] if arg != '--retention'])
    for entry in apply_task_retention(args.build_root, keep_days=args.keep_days, dry_run=not args.apply):
        status = 'deleted' if entry['deleted'] else entry.get('error', 'dry-run')
        print(f"{entry['bytes'] / 1024 ** 2:8.1f} MB  {status:<9}  {entry['path']}")
    raise SystemExit(0)

Import('env')  # noqa: F821 -- provided by PlatformIO
apply(env)     # noqa: F821
