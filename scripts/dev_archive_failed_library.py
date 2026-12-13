#!/usr/bin/env python3
"""Back up one failed developer Library walk. Archive only after explicit opt-in."""
import argparse
from pathlib import Path

import dev_library_walk as library
import dev_reader_walk as walk


def checked_state(client, plan, run, saved):
    walk.verify_status(client.get_json('/api/status'), plan)
    state = walk.readiness(client, run)
    walk.require(all(state.get(k) == 0 for k in ('activeRun', 'pendingRun', 'fixtureRun')),
                 'Other reader session owns this device')
    walk.require(state.get('walkReceiptRun') == run and state['walk']['state'] == 'build-failed'
                 and state['walk']['run'] == run and state['walk']['captureReady'] is True,
                 'Missing terminal build failure')
    fixture = {'run': run}
    library.validate_library(state, fixture, 7)
    walk.validate_image_diagnostics(state, fixture)
    walk.validate_paint_diagnostics(state, fixture)
    for key in ('walk', 'library', 'imageDiagnostics', 'paintDiagnostics'):
        walk.require(state[key] == saved[key], 'Terminal record differs from the original trial')
    return state


def perform(args):
    config = walk.load_json(args.config)
    original = walk.load_json(args.original)
    fixture, = original['fixtures']
    run = fixture['run']
    walk.require(original['deviceID'] == config['deviceID'] and original['model'] in ('X3', 'X4')
                 and '-dev-' in args.expected_version and type(run) is int and run > 0, 'Enrollment mismatch')
    prior = args.original.parent / fixture['label']
    saved = walk.load_json(prior / 'terminal-readiness.json')
    report = walk.load_json(prior / 'report.json')
    walk.require(report['run'] == run and report['terminalReadiness']['sha256'] ==
                 walk.digest((prior / 'terminal-readiness.json').read_bytes()), 'Original report mismatch')
    plan = dict(original, host=walk.dev_pipeline.private_host(config['host']), expectedVersion=args.expected_version)
    client = walk.Client(plan)
    out = args.output
    out.mkdir(mode=0o700, exist_ok=False)
    state = checked_state(client, plan, run, saved)
    walk.save_json(out / 'terminal-readiness.json', state)
    before = walk.snapshot(client, plan)
    walk.save_json(out / 'before.json', before)
    walk.require(not any(row['name'].endswith('.part') for row in before['inventory']), 'Unresolved transfer')
    raw = library.backup(client, run, out / 'raw')
    _, failure = walk.diagnostic(client, run)
    walk.require(failure and failure == (prior / 'walk-build-failure.bin').read_bytes(), 'Failure record mismatch')
    walk.save_bytes(out / 'walk-build-failure.bin', failure)
    for frame in ('library-original', 'library-owned', 'final-page'):
        name = frame + '.bmp'
        key = 'capture' if frame == 'final-page' else frame
        walk.require(walk.digest((prior / name).read_bytes()) == report[key]['sha256'], 'Saved frame mismatch')
        try:
            data, _ = library.capture_frame(client, fixture, plan['model'], None if frame == 'final-page' else frame)
        except walk.HTTPFailure as error:
            if frame != 'final-page' or error.code != 409:
                raise
            # The firmware independently rejects partial or foreign screen pairs.
            walk.save_bytes(out / 'original-final-page.bmp', (prior / name).read_bytes())
            print('Generic slot unavailable. Final page verified from the original report only.')
            continue
        walk.require(data == (prior / name).read_bytes(), 'Original capture mismatch')
        walk.save_bytes(out / name, data)
    print('Verified prior failure record, diagnostics and both Library frames. Current state backed up.', flush=True)
    if not args.archive:
        return
    checked_state(client, plan, run, saved)
    walk.require(before == walk.snapshot(client, plan), 'State changed during backup')
    walk.save_json(out / 'submitted.json', {'run': run, 'action': 'archive-failed-library'})
    # Never retry an ambiguous POST. A new trial requires independent fresh-readiness checks.
    client.request('POST', library.API, {'run': run, 'action': 'archive-failed-library',
                                       'backupConfirmed': 'true'}, expected=204)
    state = walk.readiness(client, run)
    walk.save_json(out / 'after-readiness.json', state)
    walk.fresh_readiness(state, run)
    after = walk.snapshot(client, plan)
    walk.save_json(out / 'after.json', after)
    current = library.backup(client, run, out / 'after-raw')
    walk.require(before == after and raw == current, 'Reader state changed across archive')
    print('Archived. Original public state and protected files verified.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--original', type=Path, required=True, help='Existing Library trial plan.json')
    parser.add_argument('--expected-version', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--archive', action='store_true', help='Move verified terminal records on the reader once')
    with walk.dev_pipeline.exclusive(walk.ROOT / 'build/dev-pipeline.lock'):
        walk.dev_pipeline.require_companion_stopped()
        perform(parser.parse_args())
