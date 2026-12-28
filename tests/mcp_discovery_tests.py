"""Exercise MCP discovery with no client SDK or preconfigured desktop.

py -3 tests/mcp_discovery_tests.py [--runtime <packaged folder>]
Use a Python with the MCP SDK for the in-tree adapter. The packaged test
also exports and reopens a mesh using isolated native services.
"""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import uuid

FBX = {'plan_fbx_export', 'plan_fbx_batch', 'plan_fbx_clips', 'plan_abc_samples',
       'create_model_export_plan', 'inspect_model', 'get_image_plan', 'submit_image_job', 'get_image_job'}
DESKTOP = FBX | {'open_asset', 'capture_video_frame', 'plan_image_conversion', 'plan_image_batch'}


@contextmanager
def client(command, env, *args, rpc_timeout=90, **extra):
    with subprocess.Popen([*command, *args], env={**env, **extra}, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, cwd=env['LOCALAPPDATA']) as proc:
        watchdog = threading.Timer(rpc_timeout, proc.kill)
        watchdog.start()
        sequence = 0

        def rpc(method, params=None):
            nonlocal sequence
            sequence += 1
            msg = {'jsonrpc': '2.0', 'method': method, 'params': params or {}}
            notify = method.startswith('notifications/')
            if not notify:
                msg['id'] = sequence
            proc.stdin.write(json.dumps(msg).encode() + b'\n')
            proc.stdin.flush()
            if not notify:
                line = proc.stdout.readline()
                assert line, f'{method}: adapter exited without a reply'
                reply = json.loads(line)
                assert reply.get('id') == sequence and 'result' in reply, reply
                return reply['result']

        def call(name, error=False, **args):
            reply = rpc('tools/call', dict(name=name, arguments=args))
            assert bool(reply.get('isError')) == error, reply
            if error:
                return reply['content'][0]['text']
            return reply.get('structuredContent') or json.loads(reply['content'][0]['text'])

        try:
            init = rpc('initialize', dict(protocolVersion='2025-06-18', capabilities={},
                                         clientInfo=dict(name='stdio-test', version='1')))
            rpc('notifications/initialized')
            tools = rpc('tools/list')['tools']
            names = {t['name'] for t in tools}
            assert len(names) == len(tools)
            if 'plan_fbx_export' in names:
                assert 'plan_fbx_export' in init['instructions']
                tool = next(t for t in tools if t['name'] == 'plan_fbx_export')
                assert set(tool['inputSchema']['required']) == {'input', 'output'}
            yield names, call
        finally:
            watchdog.cancel()
            proc.stdin.close()
            try:
                assert proc.wait(timeout=20) == 0
            except subprocess.TimeoutExpired:
                proc.kill()
                raise


def export(call, src, output):
    def wait(kind, key):
        for _ in range(200):
            item = call('get_image_' + kind, **{kind + '_id': key})
            if item['state'] not in ('queued', 'planning', 'running'):
                return item
            time.sleep(.05)
        raise TimeoutError(kind)

    created = call('plan_fbx_export', input=str(src), output=str(output))
    plan = wait('plan', created['plan_id'])
    assert plan['state'] == 'ready' and not output.exists(), plan
    assert Path(plan['items'][0]['preflight']['output']) == output
    job = call('submit_image_job', plan_id=plan['id'], approval_digest=plan['approval_digest'],
               idempotency_key=output.stem, acknowledge_losses=True)
    done = wait('job', job['job_id'])
    assert done['state'] == 'succeeded', done
    assert done['items'][0]['result']['output_sha256'] == hashlib.sha256(output.read_bytes()).hexdigest()
    assert call('inspect_model', input=str(output))['has_mesh']
    print('Verified FBX:', output.name, output.stat().st_size)


def check(root, runtime):
    command = ([runtime / 'mcp/formaview-mcp.exe'] if runtime else
               [sys.executable, Path(__file__).resolve().parents[1] / 'tools/mcp/image_stdio.py'])
    env = {k: v for k, v in os.environ.items() if not k.startswith('FORMAVIEW_')}
    env.update(LOCALAPPDATA=str(root), FORMAVIEW_IMAGE_STATE_ROOT=str(root / 'history'))
    link = root / 'FormaView/FormaView/mcp/connection.json'
    scope = root / '测试 scope.json'
    files = root / 'assets'
    files.mkdir()
    src = files / 'triangle.obj'
    src.write_text('v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n', encoding='ascii')
    scope.write_text(json.dumps(dict(input_roots=[str(files)], output_roots=[str(files)],
                                     allow_overwrite=False, policy_revision='discovery')), encoding='utf-8')
    with client(command, env) as (full, call):
        assert DESKTOP <= full, full
        print('Command only:', len(full), 'tools')
        assert not link.exists()
        assert 'MCP' in call('inspect_model', error=True, input=str(src))
        if runtime:
            caps = call('get_image_capabilities', source_extension='glb')
            assert caps['connection']['state'] == 'desktop_offline', caps
            assert caps['output_formats'] == ['fbx'] and caps['fbx_export']['single'] == 'plan_fbx_export'
            endpoint = 'formaview-discovery-' + uuid.uuid4().hex
            journal = root / 'service'
            journal.mkdir()
            with subprocess.Popen([runtime / 'formaview_image_service.exe', '--scope', scope,
                                   '--journal', journal, '--endpoint', endpoint], env=env,
                                  stdout=subprocess.PIPE) as service:
                try:
                    assert json.loads(service.stdout.readline())['ready']
                    link.parent.mkdir(parents=True, exist_ok=True)
                    link.write_text(json.dumps(dict(endpoint=endpoint)), encoding='utf-8')
                    export(call, src, files / 'desktop.fbx')
                    link.unlink()
                    assert 'MCP' in call('inspect_model', error=True, input=str(src))
                finally:
                    service.terminate()
    with client(command, env, '--connect', str(link)) as (names, call):
        assert names == full
        assert 'MCP' in call('get_image_capabilities', error=True)
    with client(command, env, '--scope', str(root / 'missing.json'), FORMAVIEW_IMAGE_ENDPOINT='ignored') as (names, call):
        assert names == full
        assert '--scope' in call('get_image_capabilities', error=True)
    with client(command, env, FORMAVIEW_IMAGE_ENDPOINT='test-only') as (names, _):
        assert FBX <= names < full and 'open_asset' not in names
    with client(command, env, FORMAVIEW_IMAGE_SCOPE=str(scope), FORMAVIEW_IMAGE_CLI=sys.executable) as (names, _):
        assert 'convert_image' in names and not (FBX - {'inspect_model'}) & names
    for args, extra in [(['--scope', str(scope)], {}), ([], {'FORMAVIEW_DESKTOP_SCOPE': str(scope)})]:
        with client(command, env, *args, **extra) as (names, call):
            assert names == full
            if runtime:
                assert call('get_image_capabilities', source_extension='abc')['output_formats'] == ['fbx']
                outside = root / 'outside.obj'
                if not outside.exists():
                    outside.write_bytes(src.read_bytes())
                assert 'error' in call('inspect_model', input=str(outside))
                export(call, src, files / ('argument.fbx' if args else 'environment.fbx'))
                assert len(call('list_image_jobs', kind='plan')['items']) == (1 if args else 2)
    # Do not delete a still-running service's private profile out from
    # under it when TemporaryDirectory exits.
    if runtime:
        deadline = time.monotonic() + 45
        while list((root / 'history').glob('mcp-exports/*/worker.lock')):
            if time.monotonic() >= deadline:
                raise TimeoutError('Scoped export worker did not retire after idle')
            time.sleep(.2)
    print('MCP discovery checks passed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime', type=Path)
    runtime = parser.parse_args().runtime
    with tempfile.TemporaryDirectory(prefix='formaview-stdio-') as path:
        check(Path(path), runtime.resolve() if runtime else None)
