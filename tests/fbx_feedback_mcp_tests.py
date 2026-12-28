"""Windows end-to-end FBX regressions. No scene files or desktop settings are modified.

Run with --adapter <runtime>/mcp/formaview-mcp.exe --output <new-directory>.
A source image_stdio.py next to the same runtime layout is also accepted.
The fixtures are deterministic synthetic ActorX files, not user data.
"""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import sys
import time

from mcp_discovery_tests import client


def chunk(name, stride, data=b''):
    return struct.pack('<20sIII', name, 1999801, stride, len(data) // stride if stride else 0) + data


def make_rig(folder, bone_count, side=100, clips=35, frames=3, moving=1, rates=None):
    """A weighted grid with unique faces, non-axial rotations and terminal holds."""
    bones = b''.join(struct.pack('<64sIII4f3ff3f', f'b{i}'.encode(), 0, 0 if i else bone_count - 1, 0,
                                 0, 0, 0, 1, i, 0, 0, 1, 1, 1, 1)
                     for i in range(bone_count))
    points, wedges, weights, faces = (bytearray() for _ in range(4))
    for y in range(side + 1):
        for x in range(side + 1):
            i = y * (side + 1) + x
            points.extend(struct.pack('<3f', x, y, 0))
            wedges.extend(struct.pack('<IffI', i, x / side, y / side, 0))
            weights.extend(struct.pack('<fII', 1, i, i % bone_count))
            if x < side and y < side:
                faces.extend(struct.pack('<3HBBI', i, i + 1, i + side + 1, 0, 0, 1))
                faces.extend(struct.pack('<3HBBI', i + 1, i + side + 2, i + side + 1, 0, 0, 1))
    mesh = folder / 'grid.psk'
    mesh.write_bytes(chunk(b'ACTRHEAD', 0) + chunk(b'REFSKELT', 120, bones) +
                     chunk(b'PNTS0000', 12, points) + chunk(b'VTXW0000', 16, wedges) +
                     chunk(b'FACE0000', 12, faces) + chunk(b'MATT0000', 88, struct.pack('<64s6I', b'grid', *([0]*6))) +
                     chunk(b'RAWWEIGHTS', 12, weights))
    fps = struct.unpack('<f', struct.pack('<f', 23.976))[0]
    info, keys = bytearray(), bytearray()
    for clip in range(clips):
        rate = rates[clip] if rates else fps
        info.extend(struct.pack('<64s64s4i3f3i', f'clip{clip:02}'.encode(), b'group', bone_count,
                                0, 0, 0, 0, frames, rate, 0, frames*clip, frames))
        for frame in range(frames):
            rotation = ((0, 0, 0, 1), (-.09, -.12, -.06, 1), (.15, -.09, .06, 1))[frame % 3]
            for i in range(bone_count):
                q = rotation if i and (i - 1 - clip) % (bone_count - 1) < moving else (0, 0, 0, 1)
                magnitude = math.hypot(*q)
                keys.extend(struct.pack('<3f4ff', i if i else frame, 0, 0, *(v/magnitude for v in q), 1/rate))
    animation = folder / 'motion.psa'
    animation.write_bytes(chunk(b'ANIMHEAD', 0) + chunk(b'BONENAMES', 120, bones) +
                          chunk(b'ANIMINFO', 168, info) + chunk(b'ANIMKEYS', 32, keys))
    return mesh, animation, fps


def wait(call, kind, identity, *, summary=False, expected='ready'):
    deadline = time.monotonic() + 540
    while time.monotonic() < deadline:
        item = call('get_image_' + kind, **{kind + '_id': identity}, summary_only=summary)
        assert 'state' in item, item
        if item['state'] not in ('running', 'queued', 'planning'):
            if item['state'] != expected:
                raise AssertionError(str(item)[:500] + ' ' + str([
                    v.get('error') for v in item.get('items', []) if v.get('error')])[:800])
            return item
        time.sleep(.05)
    raise TimeoutError(identity)


def verify_fbx(path, fps, clips, frames=3, version=7400):
    """Read the binary GlobalSettings, not just the producer's report."""
    data = path.read_bytes()
    assert data.startswith(b'Kaydara FBX Binary') and struct.unpack_from('<I', data, 23)[0] == version

    def values(name, code):
        # Match the exact typed property prefix (string name, type, label,
        # flags, scalar). Exclude the SDK's default AnimationStack template.
        p = 0
        prefix = struct.pack('<cI', b'S', len(name)) + name
        while (p := data.find(prefix, p)) != -1:
            p += len(prefix)
            if data[p:p+1] != b'S':
                continue
            for _ in range(3):
                assert data[p:p+1] == b'S'
                p += 5 + struct.unpack_from('<I', data, p+1)[0]
            assert data[p:p+1] == code
            yield struct.unpack_from({b'I': '<i', b'L': '<q', b'D': '<d'}[code], data, p+1)[0]

    assert list(values(b'TimeMode', b'I')) == [14]
    assert list(values(b'CustomFrameRate', b'D')) == [fps]
    assert list(values(b'TimeSpanStart', b'L')) == [0]
    stop, = values(b'TimeSpanStop', b'L')
    assert abs(stop / 46186158000 - frames / fps) < 1 / 141120000
    for prop in (b'LocalStop', b'ReferenceStop'):
        assert [t for t in values(prop, b'L') if t] == [stop] * clips


def export_result(call, plan, key, expected='succeeded'):
    response = call('submit_image_job', plan_id=plan['id'], approval_digest=plan['approval_digest'],
                    idempotency_key=key, acknowledge_losses=True)
    return wait(call, 'job', response['job_id'], expected=expected)['items']


def verify_reduction(call, src, dst):
    limited = src / 'limited'
    limited.mkdir()
    mesh, anim, fps = make_rig(limited, 7, clips=1)
    for cap, policy, expected in [(32, 'bounded', 'succeeded'), (32, 'strict', 'failed'),
                                  (16, 'bounded', 'failed')]:
        name = f'{policy}-{cap}'
        dest = dst / (name + '.fbx')
        created = call('plan_fbx_export', input=str(mesh), animation=str(anim), output=str(dest),
                       bake_policy=policy, max_sample_subdivisions=cap)
        plan = wait(call, 'plan', created['plan_id'])
        entry, = export_result(call, plan, name, expected)
        if expected == 'failed':
            assert not dest.exists() and entry['error']['code'] == 'unsupported'
            continue
        result = entry['result']
        assert result['precision_reduced_clips'] == 1
        assert any(n['code'] == 'fbx_bake_precision_reduced' for n in result['notices'])
        clip, = result['clips']
        assert clip['precision_limit'] == 'subdivision_limit'
        assert .0005 < clip['audited_skin_position_bound'] <= .002
        assert clip['bake_fps'] == fps * cap and clip['fps'] == fps
        verify_fbx(dest, fps, 1)
        # Exercise the generic scene reader and re-export as well as ActorX.
        source = src / 'reimport.fbx'
        source.write_bytes(dest.read_bytes())
        catalog = call('inspect_model', input=str(source))
        imported, = catalog['clips']
        assert imported['fps'] == fps and abs(imported['end'] - 3/fps) < 1 / 141120000
        second = dst / 'roundtrip.fbx'
        reexport = call('plan_fbx_export', input=str(source), output=str(second), clip_ids=[imported['id']])
        export_result(call, wait(call, 'plan', reexport['plan_id']), 'roundtrip')
        verify_fbx(second, fps, 1, version=7700)
    print('PASS: audited reduction, strict and hard-limit rejection, reimport / scene roundtrip')


def verify_mixed(call, src, dst):
    folder = src / 'mixed'
    folder.mkdir()
    mesh, anim, fps = make_rig(folder, 7, side=6, clips=3, rates=(30, 23.976, 23.976))
    path = dst / 'mixed.fbx'
    created = call('plan_fbx_export', input=str(mesh), animation=str(anim), output=str(path))
    plan = wait(call, 'plan', created['plan_id'])
    check = plan['items'][0]['preflight']
    assert check['bake']['mixed_source_fps'] and check['bake']['timeline_fps'] == 30
    assert any(n['code'] == 'fbx_shared_timeline_rate' for n in check['notices'])
    export_result(call, plan, 'mixed')
    source = src / 'mixed.fbx'
    source.write_bytes(path.read_bytes())
    clips = call('inspect_model', input=str(source))['clips']
    assert [c['fps'] for c in clips] == [30, fps, fps], clips
    # Select through the binary take directory, not the original PSA.
    split = call('plan_fbx_clips', input=str(source), output_directory=str(dst), clips_per_file=3)
    parts = wait(call, 'plan', split['plan_id'])
    assert [len(i['preflight']['clips']) for i in parts['items']] == [1, 2]
    first, second = export_result(call, parts, 'mixed-shards')
    assert first['result']['clips'][0]['fps'] == 30
    verify_fbx(Path(second['result']['committed_output']), fps, 2, version=7700)
    print('PASS: mixed-FPS FBX reopens with source take rates and splits by actual FPS')


def run(args):
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    src, dst = root / 'source', root / 'exports'
    src.mkdir()
    dst.mkdir()
    mesh, animation, fps = make_rig(src, args.bones, frames=args.frames, moving=args.moving)
    scope = root / 'scope.json'
    policy = dict(input_roots=[str(src)], output_roots=[str(dst)], allow_overwrite=False)
    scope.write_text(json.dumps(policy), encoding='utf-8')
    env = {k: v for k, v in os.environ.items() if not k.startswith('FORMAVIEW_')}
    env.update(FORMAVIEW_IMAGE_STATE_ROOT=str(root / 'state'), LOCALAPPDATA=str(root))
    command = [args.adapter.resolve()] if args.adapter.suffix == '.exe' else [sys.executable, args.adapter.resolve()]

    def connect():
        return client(command, env, '--scope', str(scope), rpc_timeout=600)

    dest = dst / 'all.fbx'
    export = dict(input=str(mesh), animation=str(animation), output=str(dest), bake_memory_mib=args.mib)
    with connect() as (_, call):
        t0 = time.monotonic()
        created = call('plan_fbx_export', **export)
        print('plan before stdio EOF:', created, flush=True)
        plan_id = created['plan_id']
    with connect() as (_, call):
        assert any(r['id'] == plan_id and r['created_at'] for r in call('list_image_jobs', kind='plan')['items'])
        plan = wait(call, 'plan', plan_id)
        assert 'error' in call('retry_image_plan', plan_id=plan_id)
        check = plan['items'][0]['preflight']
        assert not dest.exists() and len(check['clips']) == 35
        assert check['bake']['memory_bytes'] == args.mib * 1024**2
        assert check['bake']['timeline_fps'] == fps
        assert any(x['code'] == 'fbx_bake_bounded' for x in check['losses'])
        submit = dict(plan_id=plan_id, approval_digest=plan['approval_digest'], idempotency_key='35-clips')
        assert 'error' in call('submit_image_job', **submit)
        submit['acknowledge_losses'] = True
        job = call('submit_image_job', **submit)
        print('job before stdio EOF:', job, flush=True)
    if args.offline:
        # No adapter or polling connection should be necessary for progress.
        # A high-motion stress run may take longer than an interactive RPC.
        deadline = time.monotonic() + 1800
        while not dest.exists():
            if time.monotonic() >= deadline:
                raise TimeoutError('No FBX appeared while the client was detached')
            time.sleep(.2)
        print('Output committed without a connected client', flush=True)
    with connect() as (_, call):
        assert any(r['id'] == job['job_id'] for r in call('list_image_jobs')['items'])
        assert call('submit_image_job', **submit)['job_id'] == job['job_id']
        info = wait(call, 'job', job['job_id'], expected='succeeded')['items'][0]['result']
        duration = time.monotonic() - t0
        assert info['output_sha256'] == hashlib.sha256(dest.read_bytes()).hexdigest()
        assert len(info['clips']) == 35
        verify_fbx(dest, fps, 35, args.frames)
        assert max(info['audited_world_matrix_error'], info['audited_skin_position_bound']) <= .002
        for c in info['clips']:
            assert c['fps'] == fps and abs(c['end'] - args.frames / fps) < 1.e-12
            assert c['precision_reduced'] == (max(c['audited_world_matrix_error'], c['audited_skin_position_bound']) > .0005)
            assert bool(c.get('precision_limit')) == c['precision_reduced']
        summary = {k: info[k] for k in ('bake', 'bake_samples', 'precision_reduced_clips', 'dense_key_clips',
                   'audited_world_matrix_error', 'audited_skin_position_bound', 'encoded_bytes')}
        summary.update(seconds=duration, triangles=20000, bones=args.bones, clips=35, frames=args.frames, moving=args.moving)
        print('combined', summary, flush=True)
        (root / 'report.json').write_text(json.dumps(summary, indent=2))
        assert 'power of two' in call('plan_fbx_export', **export, max_sample_subdivisions=3, error=True)
        too_small = call('plan_fbx_export', **dict(export, bake_memory_mib=1, output=str(dst/'too-small.fbx')))
        refused = wait(call, 'plan', too_small['plan_id'], expected='failed')
        assert refused['items'][0]['error']['code'] == 'resource_limit'
        details = refused['items'][0]['error']['details']
        assert details['next_step'] == 'plan_fbx_clips' and details['clips_per_file'] == '1'
        assert int(details['bake_memory_bytes']) == 1024**2
        assert not (dst/'too-small.fbx').exists()
        split = call('plan_fbx_clips', input=str(mesh), animation=str(animation),
                     output_directory=str(dst), clips_per_file=8, bake_policy='strict')
        shards = wait(call, 'plan', split['plan_id'])
        assert [len(i['preflight']['clips']) for i in shards['items']] == [8, 8, 8, 8, 3]
        assert all(i['preflight']['bake']['policy'] == 'strict' for i in shards['items'])
        assert len(set(i['preflight']['output'] for i in shards['items'])) == 5
        if args.frames == 3 and args.bones <= 16:
            for item, count in zip(export_result(call, shards, 'split'), [8, 8, 8, 8, 3], strict=True):
                verify_fbx(Path(item['result']['committed_output']), fps, count)
        print('PASS: duration, audit, reconnect, idempotency, loss approval, budget refusal, 5 shards')
        verify_reduction(call, src, dst)
        verify_mixed(call, src, dst)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--adapter', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--bones', type=int, default=7)
    parser.add_argument('--offline', action='store_true')
    parser.add_argument('--moving', type=int, default=1)
    parser.add_argument('--frames', type=int, default=3)
    parser.add_argument('--mib', type=int, default=256)
    run(parser.parse_args())
