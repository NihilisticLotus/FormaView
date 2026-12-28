"""Exercise large directory -> FBX plans, without sending a list of paths to MCP.

By default plan/convert the first and last pages, and test invalidation. Pass
--all-pages for a throughput run. Always use a fresh --output directory.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import sys
import time

from fbx_feedback_mcp_tests import client, make_rig, wait


def run(args):
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    src, dst = root / 'input', root / 'output'
    src.mkdir()
    dst.mkdir()
    env = {k: v for k, v in os.environ.items() if not k.startswith('FORMAVIEW_')}
    env.update(LOCALAPPDATA=str(root), FORMAVIEW_IMAGE_STATE_ROOT=str(root / 'state'))
    scope = root / 'scope.json'
    scope.write_text(json.dumps(dict(input_roots=[str(src)], output_roots=[str(dst)],
                                    allow_overwrite=False)), encoding='utf-8')
    adapter = args.adapter.resolve()
    command = [adapter] if adapter.suffix == '.exe' else [sys.executable, adapter]
    if args.format == 'psk':
        template, _, _ = make_rig(root, 128)
    folders = [src / f'part-{i:02}' for i in range(5)]
    for folder in folders:
        folder.mkdir()
    expected = []
    for i in range(args.count):
        path = folders[i % 5] / f'asset-{i//5:06}.{args.format}'
        if args.format == 'psk':
            shutil.copyfile(template, path)
        else:
            path.write_text(f'v 0 0 0\nv 1 0 0\nv 0 {i+1} 0\nf 1 2 3\n', encoding='ascii')
        expected.append(dst / path.relative_to(src).with_suffix('.fbx'))
    expected.sort(key=str)
    (src / 'not-a-mesh.txt').write_text('ignore')
    config = dict(output_directory=str(dst), source_root=str(src), recursive=True, source_format=args.format,
                  include_animations=False, page_size=args.page_size)
    stats, converted = [], []
    with client(command, env, '--scope', str(scope), rpc_timeout=5400) as (_, call):
        caps = call('get_image_capabilities')
        assert caps['max_export_plan_items'] == 4096
        assert 'separate' in call('plan_fbx_batch', error=True, **dict(config, output_directory=str(src)))
        assert 'membership_digest' in call('plan_fbx_batch', error=True, **config, page_offset=1)
        start = time.perf_counter()
        offset, digest = 0, None
        while offset is not None:
            t = time.perf_counter()
            options = dict(config, page_offset=offset)
            if digest:
                options['membership_digest'] = digest
            created = call('plan_fbx_batch', **options)
            assert 'plan_id' in created, created
            page = created['directory_page']
            size = min(args.page_size, args.count - offset)
            assert page['total'] == args.count and page['offset'] == offset and page['count'] == size
            assert digest is None or digest == page['membership_digest']
            digest = page['membership_digest']
            plan = wait(call, 'plan', created['plan_id'], summary=True)
            assert plan['total'] == size and plan['item_counts'] == {'ready': size}, plan
            if size > 64:
                assert plan['batch_count'] == (size + 15) // 16
            entry = call('get_image_plan', plan_id=plan['id'], limit=1)['items'][0]
            assert entry['request']['options']['static_mesh']
            assert 'encoded_bytes' not in entry['preflight']
            assert not expected[offset].exists()
            t2 = time.perf_counter()
            submitted = call('submit_image_job', plan_id=plan['id'], approval_digest=plan['approval_digest'],
                             acknowledge_losses=True, idempotency_key=f'page-{offset}')
            assert 'job_id' in submitted, submitted
            job = wait(call, 'job', submitted['job_id'], summary=True, expected='succeeded')
            assert job['item_counts'] == {'succeeded': size}, job
            done = time.perf_counter()
            stats.append(dict(offset=offset, count=size, preflight=t2-t, write=done-t2))
            print('page', stats[-1], flush=True)
            converted.extend(expected[offset:offset+size])
            offset = page['next_offset']
            if offset and not args.all_pages:
                offset = ((args.count-1)//args.page_size)*args.page_size
        elapsed = time.perf_counter() - start
        # Page offsets must not silently shift when the input set changes.
        (src / ('another.' + args.format)).write_bytes(b'new directory entry')
        changed = call('plan_fbx_batch', **config, page_offset=1, membership_digest=digest)
        assert changed['error']['code'] == 'input_changed', changed
    assert sorted(dst.rglob('*.fbx'), key=str) == converted
    for output in converted:
        with output.open('rb') as f:
            assert f.read(18) == b'Kaydara FBX Binary'
    result = dict(format=args.format, directory_count=args.count, exported=len(converted), seconds=elapsed,
                  per_second=len(converted)/elapsed, pages=stats)
    (root / 'report.json').write_text(json.dumps(result, indent=2))
    print('PASS: directory pages, relative paths, membership change, outputs',
          len(converted), round(elapsed, 3), 's', round(result['per_second'], 2), 'FBX/s')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--adapter', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--format', choices=['obj', 'psk'], default='obj')
    parser.add_argument('--count', type=int, default=4101)
    parser.add_argument('--page-size', type=int, default=128)
    parser.add_argument('--all-pages', action='store_true')
    run(parser.parse_args())
