"""FormaView MCP: static folder -> FBX, Python 3.10+, no MCP SDK.
Use 'plan' to review, then 'submit' with the printed digest. Repeat the same submit
after a client disconnect. This client never requests overwrite, rename or deletion.
"""
import argparse
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import threading
import time


def require(condition, message):
    if not condition:
        raise RuntimeError(str(message))


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


@contextmanager
def client(exe, scope):
    with subprocess.Popen([str(exe), '--scope', str(scope)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW) as child:
        sequence = 0

        def rpc(method, params):
            nonlocal sequence
            sequence += 1
            request = dict(jsonrpc='2.0', method=method, params=params)
            notify = method.startswith('notifications/')
            if not notify:
                request['id'] = sequence
            child.stdin.write(json.dumps(request).encode() + b'\n')
            child.stdin.flush()
            if notify:
                return
            timer = threading.Timer(180, child.kill)
            timer.start()
            try:
                while True:
                    line = child.stdout.readline()
                    require(line, 'MCP 已断开或单次调用超时；核对适配器与 scope。提交中断可重跑原 submit 命令。')
                    msg = json.loads(line)
                    if msg.get('id') == sequence:
                        require('result' in msg, msg.get('error'))
                        return msg['result']
            finally:
                timer.cancel()

        def call(name, **args):
            result = rpc('tools/call', dict(name=name, arguments=args))
            require(not result.get('isError'), result.get('content'))
            value = result.get('structuredContent') or json.loads(result['content'][0]['text'])
            require('error' not in value, value.get('error'))
            return value

        try:
            rpc('initialize', dict(protocolVersion='2025-06-18', capabilities={},
                                   clientInfo=dict(name='formaview-folder', version='1.0')))
            rpc('notifications/initialized', {})
            tools = {t['name']: t for t in rpc('tools/list', {})['tools']}
            require('source_format' in tools['plan_fbx_batch']['inputSchema']['properties'],
                    'MCP 版本太旧，需使用支持目录分页的 formaview-mcp.exe。')
            yield call
        finally:
            try:
                child.stdin.close()
            except BrokenPipeError:
                pass
            try:
                child.wait(15)
            except subprocess.TimeoutExpired:
                child.kill()


def wait(call, kind, key):
    while True:
        row = call('get_image_' + kind, **{kind + '_id': key}, summary_only=True)
        if row['state'] not in ('planning', 'queued', 'running'):
            require(row['state'] == ('ready' if kind == 'plan' else 'succeeded'), row)
            return row
        time.sleep(.35)


def verify_summary(row, count):
    actions = row.get('planned_outputs', {})
    require(set(actions) <= {'create', 'skip'} and sum(e['count'] for e in actions.values()) == count,
            '检测到非新建或跳过的操作，停止。')
    require(row['total'] == count and not row.get('errors_by_code'), row)


def plan(call, args, scope_sha):
    root, output = args.input.resolve(strict=True), args.output.resolve(strict=True)
    require(root.is_dir() and output.is_dir(), '输入和输出都必须是已有目录。')
    require(args.review.parent.is_dir(), '清单的父目录不存在。')
    require(not args.review.exists(), '核对清单已存在，请指定新文件名。')
    require(all(not args.review.is_relative_to(p) for p in [root, output]), '清单请放在输入、输出目录以外。')
    options = dict(source_root=str(root), output_directory=str(output), source_format=args.format,
                   recursive=True, include_animations=False, conflict='skip', page_size=args.page_size)
    entries, offset, member = [], 0, None
    while offset is not None:
        options['page_offset'] = offset
        if member:
            options['membership_digest'] = member
        created = call('plan_fbx_batch', **options)
        page, key = created['directory_page'], created['plan_id']
        require(page['offset'] == offset and page['count'] > 0, page)
        require(page['next_offset'] in (None, offset + page['count']), '目录页顺序不连续。')
        require(not member or member == page['membership_digest'], '输入目录有变化，请重新预检。')
        member = page['membership_digest']
        print(f"预检 {offset + 1}–{offset + page['count']} / {page['total']}  plan_id={key}", flush=True)
        row = wait(call, 'plan', key)
        verify_summary(row, page['count'])
        outputs = []
        while len(outputs) < page['count']:
            part = call('get_image_plan', plan_id=key, offset=len(outputs), limit=100, outputs_only=True)
            require(part.get('items'), '输出列表不完整。')
            outputs.extend(part['items'])
        require(len(outputs) == page['count'], '输出项数量不符。')
        entries.append(dict(plan_id=key, approval_digest=row['approval_digest'], count=page['count'],
                            losses=row['losses_by_code'], actions=row['planned_outputs'], outputs=outputs))
        offset = page['next_offset']
    review = dict(schema='formaview-static-v1', scope_sha256=scope_sha, input=str(root), output=str(output),
                  format=args.format, include_animations=False, conflict='skip', membership_digest=member,
                  total=page['total'], rejected_paths=page['rejected_paths'],
                  rejected_reparse_points=page['rejected_reparse_points'], pages=entries)
    blob = json.dumps(review, indent=2, ensure_ascii=False).encode()
    with args.review.open('xb') as f:
        f.write(blob)
    print('清单：', args.review)
    print('匹配：', review['total'], '拒绝的路径：', review['rejected_paths'],
          '拒绝的重解析点：', review['rejected_reparse_points'], '有损失的页数：', sum(bool(e['losses']) for e in entries))
    print('仅预检，未导出。请核对路径、跳过项和损失后再提交。')
    print('SHA256:', digest(blob))


def submit(call, args, scope_sha):
    blob = args.review.read_bytes()
    require(args.confirm.lower() == digest(blob), '清单摘要不符，不提交。')
    review = json.loads(blob)
    require(review['schema'] == 'formaview-static-v1' and review['scope_sha256'] == scope_sha,
            '请使用原清单与相同的 scope。')
    require(review['conflict'] == 'skip' and review['include_animations'] is False, '仅支持静态新建或跳过。')
    require(sum(p['count'] for p in review['pages']) == review['total'], '清单不完整。')
    require(args.accept_losses or not any(p['losses'] for p in review['pages']),
            '有预检损失，请先查看清单；只有明确接受时才加 --accept-losses。')
    done = skipped = 0
    for index, item in enumerate(review['pages'], 1):
        key = item['plan_id']
        row = wait(call, 'plan', key)
        verify_summary(row, item['count'])
        require(row['approval_digest'] == item['approval_digest'] and row['planned_outputs'] == item['actions']
                and row['losses_by_code'] == item['losses'], '预检已改变，请重新核对。')
        job = call('submit_image_job', plan_id=key, approval_digest=item['approval_digest'],
                   idempotency_key='static-' + key, acknowledge_losses=bool(item['losses']))['job_id']
        print(f"第 {index}/{len(review['pages'])} 页  job_id={job}", flush=True)
        counts = wait(call, 'job', job)['item_counts']
        ok, skip = counts.get('succeeded', 0), counts.get('skipped', 0)
        require(ok + skip == item['count'], counts)
        done += ok
        skipped += skip
        print(f"累计：成功 {done}，已存在跳过 {skipped} / {review['total']}", flush=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    for arg in ['adapter', 'scope', 'review']:
        cli.add_argument('--' + arg, type=Path, required=True)
    modes = cli.add_subparsers(dest='mode', required=True)
    p = modes.add_parser('plan')
    p.add_argument('--input', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--format', choices='psk pskx fbx obj pmx gltf glb vrm'.split(), required=True)
    p.add_argument('--page-size', type=int, default=256)
    s = modes.add_parser('submit')
    s.add_argument('--confirm', required=True, help='SHA256 from the reviewed plan')
    s.add_argument('--accept-losses', action='store_true')
    args = cli.parse_args()
    exe, scope = args.adapter.resolve(strict=True), args.scope.resolve(strict=True)
    args.review = args.review.resolve()
    scope_sha = digest(scope.read_bytes())
    with client(exe, scope) as call:
        (plan if args.mode == 'plan' else submit)(call, args, scope_sha)


if __name__ == '__main__':
    try:
        main()
    except KeyboardInterrupt:
        sys.exit('客户端停止。已提交的作业不会因此取消；重跑相同的 submit 可继续核对与提交。')
    except (OSError, ValueError, RuntimeError, KeyError) as error:
        sys.exit('停止：' + str(error)[:1200])
