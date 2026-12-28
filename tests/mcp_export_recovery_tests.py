"""End-to-end scoped MCP lifecycle; only stop the native child owned by this test."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import time

from fbx_feedback_mcp_tests import make_rig, wait
from mcp_discovery_tests import client


def interrupt_write(call, worker, old, output, count):
    plan = wait(call, 'plan', old, summary=True)
    submit = dict(plan_id=old, approval_digest=plan['approval_digest'], acknowledge_losses=True,
                  idempotency_key='before-interruption')
    job = call('submit_image_job', **submit)['job_id']
    deadline = time.monotonic() + 30
    while len(list(output.glob('*.fbx'))) < 2:
        assert time.monotonic() < deadline, 'No commits from test worker'
        time.sleep(.02)
    worker.kill()
    worker.wait(20)
    previous = {p.name: (p.stat().st_mtime_ns, p.read_bytes()) for p in output.glob('*.fbx')}
    assert 0 < len(previous) < count
    restored = wait(call, 'job', job, summary=True, expected='interrupted')
    assert restored['item_counts']['succeeded'] == len(previous), restored
    assert call('submit_image_job', **submit)['job_id'] == job
    new = call('retry_image_plan', job_id=job)['plan_id']
    retry = wait(call, 'plan', new, summary=True)
    remaining = count - len(previous)
    assert retry['item_counts'] == {'ready': remaining}
    assert len(list(output.glob('*.fbx'))) == len(previous)
    submitted = call('submit_image_job', plan_id=new, approval_digest=retry['approval_digest'],
                     acknowledge_losses=True, idempotency_key='after-review')
    done = wait(call, 'job', submitted['job_id'], summary=True, expected='succeeded')
    assert done['item_counts'] == {'succeeded': remaining}
    assert len(list(output.glob('*.fbx'))) == count and not list(output.glob('*.tmp'))
    for name, snapshot in previous.items():
        p = output / name
        assert (p.stat().st_mtime_ns, p.read_bytes()) == snapshot
    print(f'PASS: worker interrupted mid-job, retained {len(previous)}, re-approved {remaining}', flush=True)


def test(adapter, folder, count, idle=False, writing=False):
    folder.mkdir(parents=True)
    source, output = folder / 'input', folder / 'output'
    source.mkdir()
    output.mkdir()
    mesh, _, _ = make_rig(source, 16)
    inputs = [str(mesh)]
    for i in range(1, count):
        inputs.append(str(shutil.copyfile(mesh, source / f'asset-{i:03}.psk')))
    scope = folder / 'scope.json'
    scope.write_text(json.dumps(dict(input_roots=[str(source)], output_roots=[str(output)],
                                    allow_overwrite=False, policy_revision='recovery')), encoding='utf-8')
    env = {k: v for k, v in os.environ.items() if not k.startswith('FORMAVIEW_')}
    env.update(LOCALAPPDATA=str(folder), FORMAVIEW_IMAGE_STATE_ROOT=str(folder / 'state'))
    service = adapter.parent.parent / 'formaview_image_service.exe'
    command = [adapter] if adapter.suffix == '.exe' else [sys.executable, adapter]
    with subprocess.Popen([service, '--mcp-worker', scope], stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, cwd=folder, env=env,
                          creationflags=subprocess.CREATE_NO_WINDOW) as worker:
        timeout = threading.Timer(30, worker.kill)
        timeout.start()
        try:
            assert json.loads(worker.stdout.readline())['ready']
        finally:
            timeout.cancel()
        with client(command, env, '--scope', str(scope)) as (_, call):
            created = call('plan_fbx_batch', inputs=inputs, output_directory=str(output), include_animations=False)
            old = created['plan_id']
            if writing:
                interrupt_write(call, worker, old, output, count)
                return
            if idle:
                plan = wait(call, 'plan', old, summary=True)
                assert worker.wait(45) == 0
                assert call('get_image_plan', plan_id=old, summary_only=True) == plan
                print('PASS: idle retirement and automatic reattachment', flush=True)
                return
            worker.kill()
            worker.wait(20)
            # Simulate a kill during the next endpoint publication too. A
            # partial link is neither a valid endpoint nor a reason to lose work.
            stale = next((folder / 'state').rglob('worker.pipe')).with_suffix('.pipe.Abc123')
            with stale.open('xb') as out:
                out.write(b'partial')
            # An EOF is tested independently. Here the *native* worker was lost, not just stdio.
            interrupted = wait(call, 'plan', old, summary=True, expected='interrupted')
            assert interrupted['total'] == count and stale.read_bytes() == b'partial'
            assert 'error' in call('submit_image_job', plan_id=old, approval_digest='0'*64,
                                   idempotency_key='must-not-run', acknowledge_losses=True)
            new = call('retry_image_plan', plan_id=old)['plan_id']
            assert new != old
        with client(command, env, '--scope', str(scope)) as (_, call):
            plans = {r['id']: r for r in call('list_image_jobs', kind='plan')['items']}
            assert {old, new} <= plans.keys() and plans[old]['state'] == 'interrupted'
            assert plans[new]['total'] == count
            ready = wait(call, 'plan', new, summary=True)
            assert ready['item_counts'] == {'ready': count} and ready['approval_digest']
            assert not list(output.iterdir()) and not call('list_image_jobs')['items']
            assert 'error' in call('retry_image_plan', plan_id=new)
            if count > 64:
                assert ready['batch_count'] == (count + 15) // 16
                submit = dict(plan_id=new, approval_digest=ready['approval_digest'],
                              acknowledge_losses=True, idempotency_key='approved-shards')
                job = call('submit_image_job', **submit)
        if count > 64:
            with client(command, env, '--scope', str(scope)) as (_, call):
                assert call('submit_image_job', **submit)['job_id'] == job['job_id']
                done = wait(call, 'job', job['job_id'], summary=True, expected='succeeded')
                assert done['item_counts'] == {'succeeded': count} and len(list(output.glob('*.fbx'))) == count
        different = folder / 'different.json'
        different.write_text(scope.read_text().replace('recovery', 'isolated'), encoding='utf-8')
        with client(command, env, '--scope', str(different)) as (_, call):
            assert not call('list_image_jobs', kind='plan')['items']
            assert 'error' in call('get_image_plan', plan_id=new)
        print(f'PASS: {count} meshes, interrupted preflight, fresh review, reconnect and isolation', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--adapter', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    test(args.adapter.resolve(), root / 'individual', 48)
    test(args.adapter.resolve(), root / 'group', 81)
    test(args.adapter.resolve(), root / 'write', 48, writing=True)
    test(args.adapter.resolve(), root / 'group-write', 81, writing=True)
    test(args.adapter.resolve(), root / 'idle', 1, idle=True)
