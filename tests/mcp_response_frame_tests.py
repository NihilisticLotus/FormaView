"""Check the native 4 MiB JSON limit. Set FORMAVIEW_TEST_IMAGE_CLI to also check --endpoint."""
import asyncio
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import patch
import uuid


LIMIT = 4 * 1024 * 1024


def frame(size, ending):
    return b'{"p":"' + b'x' * (size - 8) + b'"}' + ending


if __name__ == '__main__' and sys.argv[1:] == ['--emit-reply']:
    request = json.load(sys.stdin.buffer)
    sys.stdout.buffer.write(frame(request['size'], request['ending'].encode()))
    sys.exit(0)


import pywintypes
import win32file
import win32pipe

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools' / 'mcp'))
import image_stdio


def pipe_reply(size, ending, client=image_stdio.pipe_request):
    endpoint = 'formaview-frame-test-' + uuid.uuid4().hex
    pipe = win32pipe.CreateNamedPipe(
        r'\\.\pipe' + '\\' + endpoint, win32pipe.PIPE_ACCESS_DUPLEX,
        win32pipe.PIPE_TYPE_BYTE | win32pipe.PIPE_WAIT, 1, 65536, 65536, 2000, None)

    def send():
        try:
            try:
                win32pipe.ConnectNamedPipe(pipe, None)
            except pywintypes.error as error:
                if error.winerror != 535:  # Client already connected.
                    raise
            win32file.ReadFile(pipe, 1024)
            # Flush before LF to exercise a delimiter split across separate reads.
            win32file.WriteFile(pipe, frame(size, ending[:-1]))
            win32file.FlushFileBuffers(pipe)
            win32file.WriteFile(pipe, ending[-1:])
            win32file.FlushFileBuffers(pipe)
        except pywintypes.error as error:
            if error.winerror not in (109, 232, 233):  # Oversized reply closed by the reader.
                raise
        finally:
            pipe.Close()

    with ThreadPoolExecutor(1) as worker:
        sending = worker.submit(send)
        try:
            return client(endpoint, b'{}\n')
        finally:
            sending.result(timeout=15)


class ResponseFrameTests(unittest.TestCase):
    def check_size(self, read, size, ending):
        with self.subTest(size=size, ending=ending):
            if size > LIMIT:
                with self.assertRaisesRegex(RuntimeError, 'exceeds four MiB'):
                    read()
            else:
                self.assertEqual(len(read()['p']), size - 8)

    def test_named_pipe(self):
        for ending in (b'\n', b'\r\n'):
            for size in (LIMIT - 1, LIMIT, LIMIT + 1):
                self.check_size(lambda: pipe_reply(size, ending), size, ending)

    @unittest.skipUnless(os.environ.get('FORMAVIEW_TEST_IMAGE_CLI'), 'Native CLI path not provided')
    def test_native_endpoint(self):
        def read(endpoint, request):
            process = subprocess.run([os.environ['FORMAVIEW_TEST_IMAGE_CLI'], '--endpoint', endpoint],
                                     input=request, capture_output=True, timeout=20)
            response = json.loads(process.stdout)
            if process.returncode:
                self.assertEqual(process.returncode, 1)
                self.assertEqual(response['error']['code'], 'resource_limit', response)
                raise RuntimeError(response['error']['message'])
            return response

        for ending in (b'\n', b'\r\n'):
            for size in (LIMIT - 1, LIMIT, LIMIT + 1):
                self.check_size(lambda: pipe_reply(size, ending, read), size, ending)

    def test_cli_stdout(self):
        # Feed exact-size replies through the adapter's real subprocess stdin/stdout path.
        spawn = asyncio.create_subprocess_exec

        async def start_fixture(_exe, _scope_option, _scope, **options):
            return await spawn(sys.executable, __file__, '--emit-reply', **options)

        env = {'FORMAVIEW_IMAGE_CLI': sys.executable, 'FORMAVIEW_IMAGE_SCOPE': str(Path(__file__).resolve())}
        with patch.dict(os.environ, env), patch.object(image_stdio, 'active_endpoint', None), \
                patch.object(asyncio, 'create_subprocess_exec', start_fixture):
            for ending in (b'', b'\n', b'\r\n'):
                for size in (LIMIT - 1, LIMIT, LIMIT + 1):
                    request = dict(size=size, ending=ending.decode())
                    self.check_size(lambda: asyncio.run(image_stdio.native_request(request)), size, ending)


if __name__ == '__main__':
    unittest.main()
