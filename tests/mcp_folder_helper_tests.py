"""Check the standalone directory helper against a packaged FormaView adapter."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys


def run(args):
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    src, dst = root / 'input', root / 'output'
    source_dir, dest_dir = src / '模型 1', dst / '模型 1'
    source_dir.mkdir(parents=True)
    dest_dir.mkdir(parents=True)
    for i in range(113):
        (source_dir / f'示例-{i:03}.obj').write_text(f'v 0 0 0\nv 1 0 0\nv 0 {i+1} 0\nf 1 2 3\n', encoding='ascii')
    keep = dest_dir / '示例-004.fbx'
    keep.write_bytes(b'preserve')
    scope, review = root / 'scope.json', root / 'review.json'
    scope.write_text(json.dumps(dict(input_roots=[str(src)], output_roots=[str(dst)],
                                    allow_overwrite=False)), encoding='utf-8')
    env = {k: v for k, v in os.environ.items() if not k.startswith('FORMAVIEW_')}
    env.update(FORMAVIEW_IMAGE_STATE_ROOT=str(root / 'state'), LOCALAPPDATA=str(root), PYTHONUTF8='1')
    command = [sys.executable, '-B', Path(__file__).resolve().parents[1] / 'tools/mcp/fbx_folder.py',
               '--adapter', args.adapter.resolve(), '--scope', scope, '--review', review]

    def invoke(*params, refuse=None):
        completed = subprocess.run([*command, *params], cwd=root, env=env, capture_output=True,
                                   encoding='utf-8', timeout=360)
        if refuse:
            assert completed.returncode != 0 and refuse in completed.stderr, completed
        else:
            assert completed.returncode == 0, completed
        return completed.stdout

    def snapshot():
        return {p: (p.stat().st_mtime_ns, hashlib.sha256(p.read_bytes()).hexdigest())
                for p in dst.rglob('*.fbx')}

    original = snapshot()
    invoke('plan', '--input', src, '--output', dst, '--format', 'obj', '--page-size', '111')
    pages = json.loads(review.read_bytes())['pages']
    assert [len(p['outputs']) for p in pages] == [111, 2]
    assert pages[0]['actions']['skip']['count'] == 1
    assert all('obj_coordinate_assumption' in p['losses'] for p in pages)
    sha = hashlib.sha256(review.read_bytes()).hexdigest()
    invoke('submit', '--confirm', 'wrong', refuse='清单摘要不符')
    invoke('submit', '--confirm', sha, refuse='有预检损失')
    assert snapshot() == original
    submit = ['submit', '--confirm', sha, '--accept-losses']
    results = invoke(*submit)
    first = snapshot()
    assert len(first) == 113 and first[keep] == original[keep]
    replay = invoke(*submit)
    assert snapshot() == first and replay == results and results.count('job_id=') == 2
    print('PASS: folder preview, loss review, skip and idempotent multi-page submit')


if __name__ == '__main__':
    cli = argparse.ArgumentParser()
    cli.add_argument('--adapter', required=True, type=Path)
    cli.add_argument('--output', required=True, type=Path)
    run(cli.parse_args())
