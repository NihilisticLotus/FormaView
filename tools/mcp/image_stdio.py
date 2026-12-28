"""FormaView stdio server. Discovery is independent of desktop availability.

The default connection follows the local desktop's opt-in sharing switch.
Only explicit scope configuration starts a private host. No MCP client
configuration, file permissions or default export directories are created.
"""
import argparse
import asyncio
from contextlib import AsyncExitStack, asynccontextmanager
import json
import os
from pathlib import Path
import subprocess
import sys
import re
import time
from typing import Any, Literal

from mcp.server.fastmcp import FastMCP
from mcp.types import ToolAnnotations
from mcp.types import LATEST_PROTOCOL_VERSION
from mcp.shared.version import SUPPORTED_PROTOCOL_VERSIONS
from pydantic import BaseModel, ConfigDict, Field, FiniteFloat


def default_desktop_link() -> Path:
    # Match QStandardPaths::AppLocalDataLocation, including stdio clients that
    # pass a minimal environment without LOCALAPPDATA.
    local = os.environ.get('LOCALAPPDATA')
    if not local or not Path(local).is_absolute():
        if sys.platform == 'win32':
            import ctypes
            folder = ctypes.create_unicode_buffer(260)
            if ctypes.windll.shell32.SHGetFolderPathW(None, 0x001C, None, 0, folder) == 0:  # CSIDL_LOCAL_APPDATA
                local = folder.value
        if not local or not Path(local).is_absolute():
            local = Path.home() / 'AppData/Local'
    return Path(local) / 'FormaView/FormaView/mcp/connection.json'


def connection_settings():
    parser = argparse.ArgumentParser(
        allow_abbrev=False,
        description='FormaView stdio MCP: images, video and FBX exports. '
                    'Default: follow the desktop MCP switch; no arguments required.')
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--connect', type=Path, help='Absolute path to a desktop connection JSON file')
    modes.add_argument('--scope', type=Path, help='Absolute path to an authorized JSON scope for a private background host')
    args = parser.parse_args()
    explicit = args.connect or args.scope
    if explicit:
        if not explicit.is_absolute():
            parser.error('--connect and --scope require an absolute path')
        return args.connect, args.scope, None, False
    scope = os.environ.get('FORMAVIEW_DESKTOP_SCOPE')
    endpoint = os.environ.get('FORMAVIEW_IMAGE_ENDPOINT')
    if scope == '' or endpoint == '':
        parser.error('Remove empty FORMAVIEW_DESKTOP_SCOPE or FORMAVIEW_IMAGE_ENDPOINT values')
    if scope and endpoint:
        parser.error('Choose a background scope or an existing endpoint')
    if scope or endpoint:
        return None, scope, endpoint, False
    # The old seven-tool CLI worker must be selected explicitly, never by
    # omission. Reject an incomplete worker instead of changing permissions.
    if 'FORMAVIEW_IMAGE_CLI' in os.environ or 'FORMAVIEW_IMAGE_SCOPE' in os.environ:
        if not all(os.environ.get(k) for k in ('FORMAVIEW_IMAGE_CLI', 'FORMAVIEW_IMAGE_SCOPE')):
            parser.error('Single-file mode requires both FORMAVIEW_IMAGE_CLI and FORMAVIEW_IMAGE_SCOPE')
        return None, None, None, False
    return default_desktop_link(), None, None, True


desktop_link, background_scope, configured_endpoint, auto_desktop = (
    connection_settings() if __name__ == '__main__' else (None, None, None, False))
adapter_path = Path(sys.executable) if getattr(sys, 'frozen', False) else Path(__file__)
host_executable = adapter_path.resolve().parent.parent / 'formaview.exe'
DESKTOP_HELP = ('Open FormaView and turn on MCP in Settings > MCP and permissions. '
                'For headless access, restart the adapter with --scope <absolute scope.json> '
                'or set FORMAVIEW_DESKTOP_SCOPE.')
MAX_EXPORT_ITEMS = 4096
MAX_RESPONSE_BYTES = 4 * 1024 * 1024
batch_enabled = bool(desktop_link or configured_endpoint or background_scope)
desktop_enabled = bool(desktop_link or background_scope or (configured_endpoint and os.environ.get('FORMAVIEW_DESKTOP') == '1'))
active_endpoint = configured_endpoint
export_endpoint = None
export_lock = asyncio.Lock()
window_endpoint = None
window_process = None
window_asset = None
owned_hosts = None
window_lock = asyncio.Lock()


@asynccontextmanager
async def scoped_host(option):
    scope = Path(background_scope)
    if not scope.is_absolute() or not scope.is_file() or not host_executable.is_file():
        raise ValueError('Use the packaged adapter with --scope <absolute path to an existing scope.json>.')
    process = await asyncio.create_subprocess_exec(str(host_executable), option, str(scope), str(os.getpid()),
        stdout=asyncio.subprocess.PIPE, stdin=asyncio.subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW)
    try:
        async with asyncio.timeout(30):
            while line := await process.stdout.readline():
                if line.startswith(b'{'):
                    endpoint = json.loads(line)['endpoint']
                    break
            else:
                raise RuntimeError('Background host failed to start. Check the scope JSON and existing input/output roots.')
        yield endpoint, process
    finally:
        try:
            if 'endpoint' in locals() and process.returncode is None:
                import pywintypes
                try:
                    await asyncio.wait_for(asyncio.to_thread(pipe_request, endpoint,
                        b'{"version":1,"operation":"desktop.close"}\n'), 5)
                except pywintypes.error as error:
                    # The owned host can finish before the final pipe read.
                    if error.winerror not in (109, 233):
                        raise
                if await asyncio.wait_for(process.wait(), 10) != 0:
                    raise RuntimeError('Background FormaView exited with an error')
        finally:
            if process.returncode is None:
                process.terminate()
                await process.wait()


@asynccontextmanager
async def host_lifetime(_server):
    global active_endpoint, owned_hosts, window_endpoint, window_process, window_asset
    if not background_scope:
        yield {}
        return
    # Answer initialize and tools/list without waiting for Qt, video startup
    # or an accessible scope file. Start the private host on first use.
    async with AsyncExitStack() as stack:
        owned_hosts = stack
        try:
            yield {}
        finally:
            owned_hosts = window_endpoint = window_process = window_asset = active_endpoint = None


async def background_endpoint():
    global active_endpoint
    async with window_lock:
        if not active_endpoint:
            active_endpoint, _ = await owned_hosts.enter_async_context(scoped_host('--mcp-background'))
        return active_endpoint


def attach_export_worker():
    """Attach to the same scope's job service without tying its lifetime to stdio."""
    import msvcrt
    import pywintypes
    import win32pipe
    scope = Path(background_scope)
    executable = host_executable.with_name('formaview_image_service.exe')
    if not scope.is_absolute() or not scope.is_file() or not executable.is_file():
        raise ValueError('Use the packaged adapter with --scope <absolute path to an existing scope.json>.')
    # Do not use an asyncio child transport: closing its event loop can kill
    # the worker. No inherited stdio handles; only the startup line is read.
    process = subprocess.Popen([str(executable), '--mcp-worker', str(scope)],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        creationflags=subprocess.CREATE_NO_WINDOW, close_fds=True)
    with process.stdout as stream:
        handle = msvcrt.get_osfhandle(stream.fileno())
        # Cold recovery of tens of thousands of exports may take more than
        # 30 s. Keep this above the native owner's acquisition timeout.
        deadline = time.monotonic() + 120
        while process.poll() is None:
            if time.monotonic() >= deadline:
                raise TimeoutError('Timed out attaching to the scoped export worker.')
            try:
                if win32pipe.PeekNamedPipe(handle, 0)[1]:
                    break
            except (OSError, pywintypes.error):
                break
            time.sleep(0.025)
        line = stream.readline(4096)
    if not line:
        raise RuntimeError('Export worker unavailable. Check the --scope policy, roots and journal.')
    ready = json.loads(line)
    if ready.get('ready') is not True or not isinstance(ready.get('endpoint'), str):
        raise RuntimeError('Invalid export worker startup message.')
    return ready['endpoint']


async def scoped_export_endpoint(stale=None):
    global export_endpoint
    async with export_lock:
        if not export_endpoint or export_endpoint == stale:
            export_endpoint = await asyncio.to_thread(attach_export_worker)
        return export_endpoint


instructions = 'FormaView: inspect images and models. Query get_image_capabilities with an input extension for targets. '
if batch_enabled:
    instructions += (
        'Export models/animations to FBX with plan_fbx_export (one file), plan_fbx_batch, plan_fbx_clips '
        'or plan_abc_samples (static samples). Use inspect_model for clip IDs. For FBX and images, '
        'review get_image_plan, submit_image_job only after approval, then poll get_image_job. '
        'Keep the plan ID, job ID and idempotency key. Reconnect with the same scope to continue. '
        'For many static meshes use plan_fbx_batch with include_animations=false and source_root + '
        'source_format instead of sending thousands of paths. ')
if desktop_enabled:
    instructions += 'Use open_asset for image/video playback. Pause before stepping. '
if desktop_link:
    instructions += 'Tools remain visible while desktop sharing is off. ' + DESKTOP_HELP
server = FastMCP('FormaView', lifespan=host_lifetime, instructions=instructions)
workers = asyncio.Semaphore(2)
controls = asyncio.Semaphore(4)


def response_payload_size(frame: bytes | bytearray, *, partial: bool = False) -> int:
    # The byte budget covers JSON. Windows CLI stdout can end in CRLF; the native pipe uses LF.
    if frame.endswith(b'\r\n'):
        return len(frame) - 2
    if frame.endswith(b'\n') or (partial and frame.endswith(b'\r')):
        return len(frame) - 1
    return len(frame)


class PipeNotOpened(RuntimeError):
    """No bytes were sent. Only this failure permits reconnecting and retrying a write."""


def pipe_request(endpoint: str, message: bytes) -> dict[str, Any]:
    """Bounded native named-pipe client; no per-call process or shell."""
    import pywintypes
    import win32file
    import win32pipe
    if not re.fullmatch(r'[A-Za-z0-9_-]{1,128}', endpoint):
        raise ValueError('Invalid local endpoint name')
    name = '\\\\.\\pipe\\' + endpoint
    deadline = time.monotonic() + 300
    connection_deadline = time.monotonic() + 3
    while True:
        try:
            handle = win32file.CreateFile(name, win32file.GENERIC_READ | win32file.GENERIC_WRITE,
                0, None, win32file.OPEN_EXISTING, 0, None)
            break
        except pywintypes.error as error:
            if error.winerror != 231 or time.monotonic() >= connection_deadline:
                if error.winerror in (2, 3):
                    raise PipeNotOpened('Cannot connect to image service') from error
                raise RuntimeError('Cannot connect to image service') from error
            try: win32pipe.WaitNamedPipe(name, 100)
            except pywintypes.error: pass
    try:
        # Nonblocking pipe mode allows a bounded timeout even when a service
        # stops responding. Polling occurs only on a reserved adapter worker.
        win32pipe.SetNamedPipeHandleState(handle, win32pipe.PIPE_NOWAIT, None, None)
        offset = 0
        while offset < len(message):
            if time.monotonic() >= deadline: raise TimeoutError('Service write timed out')
            try:
                _, written = win32file.WriteFile(handle, message[offset:])
                offset += written
                if not written: time.sleep(.001)
            except pywintypes.error as error:
                if error.winerror != 232: raise
                time.sleep(.001)
        response = bytearray()
        complete = False
        while not complete:
            if time.monotonic() >= deadline: raise TimeoutError('Service response timed out')
            try:
                _, block = win32file.ReadFile(handle, 65536)
                response.extend(block)
                complete = b'\n' in block
                if not block: time.sleep(.001)
            except pywintypes.error as error:
                if error.winerror != 232: raise
                time.sleep(.001)
            if response_payload_size(response, partial=not complete) > MAX_RESPONSE_BYTES:
                raise RuntimeError('Service response exceeds four MiB')
        result = json.loads(response)
        if not isinstance(result, dict): raise RuntimeError('Invalid service response')
        return result
    finally:
        handle.Close()


def single_file_tool(**kwargs):
    return (lambda function: function) if batch_enabled else server.tool(**kwargs)


def batch_tool(**kwargs):
    return server.tool(**kwargs) if batch_enabled else (lambda function: function)


async def native_request(request: dict[str, Any], *, endpoint=None) -> dict[str, Any]:
    global window_asset
    if not endpoint and window_endpoint and request.get('asset_id') and request['asset_id']==window_asset:
        endpoint = window_endpoint
    if desktop_link:
        try:
            endpoint = json.loads(desktop_link.read_text(encoding='utf-8'))['endpoint']
            if not isinstance(endpoint, str) or not endpoint:
                raise ValueError('Missing desktop endpoint')
        except (OSError, KeyError, ValueError, TypeError) as error:
            if auto_desktop and isinstance(error, FileNotFoundError) and request['operation'] == 'capabilities':
                async with workers:
                    caps = await offline_capabilities()
                caps['connection'] = dict(state='desktop_offline', next_step=DESKTOP_HELP)
                return caps
            raise RuntimeError(DESKTOP_HELP) from error
    scoped_export = bool(background_scope and not endpoint and not request['operation'].startswith('desktop.'))
    if scoped_export:
        endpoint = await scoped_export_endpoint()
    endpoint = endpoint or active_endpoint
    if not endpoint and background_scope:
        endpoint = await background_endpoint()
    if endpoint:
        params = server.get_context().session.client_params
        if params is not None:
            request = dict(request, _mcp_client={
                'name': params.clientInfo.name, 'version': params.clientInfo.version,
                'protocol': params.protocolVersion if params.protocolVersion in SUPPORTED_PROTOCOL_VERSIONS else LATEST_PROTOCOL_VERSION})
    message = json.dumps(request, ensure_ascii=False, allow_nan=False).encode('utf-8') + b'\n'
    if len(message) > 1024 * 1024:
        raise ValueError('Request exceeds one MiB')
    lane = controls if request.get('operation') in ('get_plan', 'get_plan_outputs', 'get_plan_summary', 'get_job', 'get_job_progress', 'list_jobs', 'cancel', 'pause', 'resume', 'get_discovery') else workers
    async with lane:
        if endpoint:
            async def communicate():
                try:
                    return await asyncio.to_thread(pipe_request, endpoint, message)
                except PipeNotOpened:
                    # An idle, scoped worker retires. Never replay after a
                    # partial write, read error, timeout or user cancellation.
                    if not scoped_export:
                        raise
                    fresh = await scoped_export_endpoint(stale=endpoint)
                    return await asyncio.to_thread(pipe_request, fresh, message)
            communication = asyncio.create_task(communicate())
            try:
                result = await asyncio.shield(communication)
                if endpoint == window_endpoint and result.get('asset_id'):
                    window_asset = result['asset_id']
                return result
            except asyncio.CancelledError:
                await communication
                raise
        executable = Path(os.environ['FORMAVIEW_IMAGE_CLI'])
        scope = Path(os.environ['FORMAVIEW_IMAGE_SCOPE'])
        if not executable.is_absolute() or not scope.is_absolute():
            raise ValueError('Native executable and scope must be absolute paths')
        arguments = ['--scope', str(scope)]
        process = await asyncio.create_subprocess_exec(str(executable), *arguments,
            stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
            creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
        communication = asyncio.create_task(process.communicate(message))
        try:
            stdout, stderr = await asyncio.shield(communication)
        except asyncio.CancelledError:
            # Do not kill a writer at an unknown commit boundary merely because
            # its transport disconnected. Endpoint-mode jobs retain outcomes
            # in the service; scope-only calls have no durable job semantics.
            await communication
            raise
    if response_payload_size(stdout) > MAX_RESPONSE_BYTES:
        raise RuntimeError('Native response exceeds four MiB')
    try:
        result = json.loads(stdout)
    except (ValueError, UnicodeError) as error:
        raise RuntimeError(f'Native host returned invalid JSON (exit {process.returncode})') from error
    if process.returncode and 'error' not in result:
        raise RuntimeError(f'Native host failed (exit {process.returncode})')
    # Keep structured native errors, including out_of_scope/input_changed,
    # inside the result contract for GUI/MCP equivalence.
    return result


async def offline_capabilities():
    # The packaged binary can report its build capabilities without a scope.
    # This never starts a service, opens an asset or grants file access.
    if not host_executable.is_file():
        raise RuntimeError(DESKTOP_HELP)
    process = await asyncio.create_subprocess_exec(
        str(host_executable), '--capabilities', stdin=asyncio.subprocess.DEVNULL,
        stdout=asyncio.subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW)
    try:
        output, _ = await asyncio.wait_for(process.communicate(), 10)
    finally:
        if process.returncode is None:
            process.kill()
            await process.wait()
    if process.returncode:
        raise RuntimeError('Could not query local FormaView capabilities. ' + DESKTOP_HELP)
    return json.loads(output)


@server.tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def get_image_capabilities(source_extension: str | None = None) -> dict[str, Any]:
    """Discover image and FBX conversion tools and formats. Filter by an extension such as .JPG, glb or abc.

    Availability does not guarantee that a particular file, variant or conversion
    is compatible. Inspect actual data and review preflight before submission.
    """
    caps = await native_request({'version': 1, 'operation': 'capabilities'})
    if batch_enabled and 'fbx' in caps.get('model_export', {}).get('output_formats', []):
        caps['fbx_export'] = dict(single='plan_fbx_export', batch='plan_fbx_batch', clips='plan_fbx_clips',
                                  inspect='inspect_model', review='get_image_plan', submit='submit_image_job',
                                  status='get_image_job')
    if source_extension is None or 'error' in caps:
        return caps
    ext = source_extension.strip().lower().removeprefix('.')
    plan_limit = caps.get('max_export_plan_items', 64)
    result = {'source_extension': ext, 'kind': 'unsupported', 'output_formats': []}
    if 'connection' in caps:
        result['connection'] = caps['connection']
    if '.' + ext in caps.get('read_extensions', []):
        result.update(kind='image', output_formats=caps['write_targets'])
        if batch_enabled:
            result['variant_export'] = {'tool': 'plan_image_variants', 'output_formats': caps['write_targets']}
            result['channel_export'] = {'tool': 'plan_image_channels',
                                        'output_formats': [t for t in ('png', 'tiff', 'exr') if t in caps['write_targets']]}
        if batch_enabled and (ext in ('dds', 'exr', 'tif', 'tiff', 'ico', 'gif') or
                              (ext == 'webp' and caps.get('webp_frame_export'))):
            result['subresource_export'] = {'tool': 'plan_image_subresources', 'max_outputs_per_plan': plan_limit}
        if batch_enabled and ext == 'webp' and caps.get('webp_frame_export'):
            result['frame_export'] = {'tool': 'plan_animation_frames', 'output': 'png',
                                      'first_index': 0, 'max_frames_per_plan': plan_limit}
        if batch_enabled and ext == 'gif' and caps.get('gif_frame_export'):
            result['frame_export'] = {'tool': 'plan_gif_frames', 'output': 'png',
                                      'first_index': 0, 'max_frames_per_plan': plan_limit}
    else:
        model = caps.get('model_export', {})
        sample = model.get('abc_frame_export', {})
        if ext in model.get('input_formats', []) or ext == sample.get('input'):
            result.update(kind='model', output_formats=model['output_formats'],
                          output_axes=model['output_axes'], output_units=model['output_units'])
            if 'fbx_export' in caps:
                result['fbx_export'] = caps['fbx_export']
            if ext == sample.get('input'):
                result['frame_export'] = sample
                if batch_enabled:
                    result['sample_sequence_export'] = {'tool': 'plan_abc_samples', 'output': 'fbx',
                                                        'max_outputs_per_plan': plan_limit}
    return result


@server.tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def inspect_image(path: str, subresource: int = 0, offset: int = 0, limit: int = 100,
                        inventory_only: bool = False) -> dict[str, Any]:
    """Inspect an image's selected channels, or request just a page of descriptors with inventory_only."""
    request = {'version': 1, 'operation': 'inspect', 'input': path,
               'subresource': subresource, 'offset': offset, 'limit': limit}
    if inventory_only:
        request['inventory_only'] = True
    return await native_request(request)


@single_file_tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def preflight_image(request: dict[str, Any]) -> dict[str, Any]:
    """Validate input/output/options/conflict and return losses plus an approval digest; writes no destination file.

    request: input, output, conflict (skip/rename/overwrite), options. options
    requires target (png/jpeg/bmp/tga/tiff/webp/dds/hdr/exr) and channels
    [{source,destination}]. Use inspect's actual channel names. Source A needs
    alpha_channel='A' and source_alpha='straight' or 'premultiplied'. Explicit
    alpha_action, output_scalar, quantization, transfer, meaning, allow_lossy,
    window and metadata policies control changes; defaults preserve/reject loss.
    """
    return await native_request(dict(request, version=1, operation='preflight'))


@single_file_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=True, idempotentHint=False, openWorldHint=False))
async def convert_image(request: dict[str, Any], approval_digest: str, acknowledge_losses: bool = False) -> dict[str, Any]:
    """Execute the same preflighted parameters under the configured scope and atomically commit one output.

    The digest must match current source identity, parameters and scope. Any
    reported loss needs explicit acknowledgement. This single-file endpoint
    does not claim durable batch job IDs, retry or idempotency semantics.
    """
    return await native_request(dict(request, version=1, operation='convert',
        approval_digest=approval_digest, acknowledge_losses=acknowledge_losses))


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def discover_images(directory: str, recursive: bool = False) -> dict[str, Any]:
    """Snapshot authorized image filename membership for paged selection; writes only its discovery journal.

    Skips and reports reparse entries, never follows them. Extensions are candidates,
    not proof of decodability; each selected file is validated by plan preflight.
    Limits: 4096 images, 512 directories and 100000 visited entries. The snapshot
    does not grow when the directory later changes. Submit up to 4096 selected items within the one-MiB request budget
    per plan with explicit output paths and conversion options.
    """
    return await native_request({'version': 1, 'operation': 'discover', 'directory': directory, 'recursive': recursive})


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def discover_export_sources(directory: str, source_kind: Literal['image', 'model', 'all'] = 'all',
                                  recursive: bool = False) -> dict[str, Any]:
    """Find candidate inputs for image conversion and FBX export in an authorized directory.

    Page the snapshot via get_image_discovery. Each entry identifies its source_kind
    and absolute input path. Select images for plan_image_batch or models for plan_fbx_batch.
    Membership is based on this build's supported extensions. Preflight validates content.
    """
    return await native_request(dict(version=1, operation='discover', directory=directory,
                                     source_kind=source_kind, recursive=recursive))


@batch_tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def get_image_discovery(discovery_id: str, offset: int = 0, limit: int = 100) -> dict[str, Any]:
    """Page the snapshot from discover_images or discover_export_sources and its exclusions."""
    return await native_request({'version': 1, 'operation': 'get_discovery', 'id': discovery_id, 'offset': offset, 'limit': limit})


def image_target(suffix, capabilities):
    target = {'jpg': 'jpeg', 'jpe': 'jpeg', 'jfif': 'jpeg', 'tif': 'tiff',
              'rgbe': 'hdr'}.get(suffix, suffix)
    if target not in capabilities['write_targets']:
        raise ValueError('Choose an output extension for one of: ' + ', '.join(capabilities['write_targets']))
    return target


def path_label(path):
    text = str(path)
    return text if len(text) <= 512 else text[:255] + '…' + text[-256:]


def _normalize_destination_key(path: Path) -> str:
    text = str(path)
    if text.startswith('\\\\?\\UNC\\'):
        text = '\\\\' + text[8:]
    elif text.startswith('\\\\?\\'):
        text = text[4:]
    return os.path.normpath(text).replace('\\', '/').casefold()


def check_export_destination(first_by_output, output, index, source, conflict):
    if conflict == 'rename':
        return
    key = _normalize_destination_key(output)
    first_index, first_source = first_by_output.setdefault(key, (index, source))
    if first_index == index:
        return

    raise ValueError(f'Duplicate output {path_label(output)} for item {first_index + 1} '
                     f'({path_label(first_source)}) and item {index + 1} ({path_label(source)}). '
                     "Use source_root, include {index} in the filename, or choose conflict='rename'.")


def batch_destinations(inputs, output_directory, extension, conflict, name_template, source_root):
    directory = Path(output_directory)
    if not 1 <= len(inputs) <= MAX_EXPORT_ITEMS:
        raise ValueError('Select between 1 and 4096 input files per plan.')
    if not directory.is_absolute() or not all(Path(path).is_absolute() for path in inputs):
        raise ValueError('Choose absolute input paths and an absolute output directory.')
    root = Path(source_root) if source_root is not None else None
    if root is not None and (not root.is_absolute() or '..' in root.parts):
        raise ValueError('Choose an absolute source_root without parent traversal.')
    outputs = []
    first_by_output = {}
    for index, value in enumerate(inputs):
        path = Path(value)
        parent = directory
        if root is not None:
            if '..' in path.parts or not path.parent.is_relative_to(root):
                raise ValueError(f'Input is outside the selected source_root: {value}')
            parent = directory / path.parent.relative_to(root)
        output = parent / (path.stem + '.' + extension)
        if name_template is None and conflict != 'rename':
            check_export_destination(first_by_output, output, index, value, conflict)
        outputs.append(output)
    return outputs


async def batch_plan(items, name_template, extension, clip_names=None, channel_names=None):
    if name_template is not None:
        labels = [{'input': item['input']} for item in items]
        for field, values in (('clip', clip_names), ('channel', channel_names)):
            if values is not None:
                for label, value in zip(labels, values, strict=True):
                    if value is not None:
                        label[field] = value
        result = await native_request(dict(version=1, operation='format_export_names',
                                           pattern=name_template, extension=extension, items=labels))
        if 'error' in result:
            return result
        first_by_output = {}
        for index, (item, name) in enumerate(zip(items, result['names'], strict=True)):
            path = Path(item['output']).with_name(name)
            check_export_destination(first_by_output, path, index, item['input'], item['conflict'])
            item['output'] = str(path)
    return await create_image_plan(items)


class ChannelMapping(BaseModel):
    model_config = ConfigDict(extra='forbid')
    source: str
    destination: str


class ImageExportSettings(BaseModel):
    """Optional export settings shared by single and batch plans. Encoder fields apply only to their format."""
    model_config = ConfigDict(extra='forbid')
    scale_divisor: Literal[1, 2, 4, 8] = 1
    channels: list[ChannelMapping] | None = Field(default=None, min_length=1, max_length=256)
    alpha_channel: str | None = None
    background_linear: tuple[FiniteFloat, FiniteFloat, FiniteFloat] | None = None
    transfer: Literal['preserve', 'linear_to_srgb', 'srgb_to_linear', 'srgb_to_srgb'] = 'preserve'
    exposure: FiniteFloat = Field(default=0, ge=-64, le=64)
    non_finite: Literal['preserve', 'reject', 'replace_zero'] = 'preserve'
    metadata: Literal['preserve_supported', 'drop'] = 'preserve_supported'
    window: Literal['preserve', 'selected_data'] = 'preserve'
    png_compression: int | None = Field(default=None, ge=0, le=9)
    tiff_compression: Literal['none', 'lzw', 'deflate', 'packbits'] | None = None
    webp_lossless: bool | None = None
    exr_tiled: bool | None = None
    dds_encoding: Literal['rgba8_unorm', 'rgba8_srgb', 'rgba32_float', 'bc1_unorm', 'bc1_srgb',
                          'bc3_unorm', 'bc3_srgb', 'bc4_unorm', 'bc4_snorm', 'bc5_unorm', 'bc5_snorm',
                          'bc6h_uf16', 'bc6h_sf16', 'bc7_unorm', 'bc7_srgb'] | None = None

    def native_options(self, target, alpha_action):
        options = self.model_dump(mode='json', exclude_unset=True, exclude_none=True)
        for field, encoder in [('png_compression', 'png'), ('tiff_compression', 'tiff'),
                               ('webp_lossless', 'webp'), ('exr_tiled', 'exr'), ('dds_encoding', 'dds')]:
            if field in options and target != encoder:
                raise ValueError(f'{field} applies to {encoder} output.')
        if self.dds_encoding:
            codes = {'rgba8_unorm': 28, 'rgba8_srgb': 29, 'rgba32_float': 2, 'bc1_unorm': 71,
                     'bc1_srgb': 72, 'bc3_unorm': 77, 'bc3_srgb': 78, 'bc4_unorm': 80,
                     'bc4_snorm': 81, 'bc5_unorm': 83, 'bc5_snorm': 84, 'bc6h_uf16': 95,
                     'bc6h_sf16': 96, 'bc7_unorm': 98, 'bc7_srgb': 99}
            options['dds_format'] = codes[options.pop('dds_encoding')]
        if (alpha_action == 'composite') != (self.background_linear is not None):
            raise ValueError("Use alpha_action='composite' together with a linear RGB background.")
        if alpha_action == 'composite' or self.transfer != 'preserve' or self.exposure:
            options['meaning'] = 'colour'
        return options


def image_plan_item(info, input, output, target, subresource, alpha_action, source_alpha,
                    allow_lossy, quality, output_scalar, quantization, conflict, export_options):
    if 'error' in info:
        return info
    if 'selected_channels' not in info:
        raise ValueError('Expected an image input. Use plan_fbx_export for models.')
    names = [channel['name'] for channel in info['selected_channels']]
    alpha = export_options.get('alpha_channel', 'A' if 'A' in names else None)
    if alpha is None and info['alpha'] == 'absent' and alpha_action == 'composite':
        alpha_action = 'preserve'
    channels = [{'source': name, 'destination': name} for name in names
                if name != alpha or alpha_action == 'preserve']
    if names == ['Y', 'A'] and alpha_action == 'composite':
        channels = [{'source': 'Y', 'destination': name} for name in 'RGB']
    options = {'target': target, 'subresource': subresource,
               'source_alpha': (source_alpha or info['alpha']) if alpha else info['alpha'],
               'channels': channels, **export_options,
               'alpha_action': alpha_action, 'allow_lossy': allow_lossy,
               'quality': quality, 'quantization': quantization}
    if alpha is not None:
        options['alpha_channel'] = alpha
    if output_scalar is not None:
        options['output_scalar'] = output_scalar
    return {'input': input, 'output': output, 'options': options, 'conflict': conflict}


class ImageOutputVariant(BaseModel):
    """One output file and its independent encoding settings."""
    model_config = ConfigDict(extra='forbid')
    output: str
    alpha_action: Literal['preserve', 'drop', 'composite'] = 'preserve'
    allow_lossy: bool = False
    quality: int = 90
    output_scalar: Literal['uint8', 'uint16', 'half', 'float32'] | None = None
    quantization: Literal['reject_loss', 'clamp_round'] = 'reject_loss'
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip'
    settings: ImageExportSettings | None = None

    def plan_item(self, caps, info, input, subresource, source_alpha):
        target = image_target(Path(self.output).suffix.lower().removeprefix('.'), caps)
        options = (self.settings or ImageExportSettings()).native_options(target, self.alpha_action)
        return image_plan_item(info, input, self.output, target, subresource, self.alpha_action, source_alpha,
                               self.allow_lossy, self.quality, self.output_scalar, self.quantization,
                               self.conflict, options)


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_image_variants(
    input: str, variants: list[ImageOutputVariant], subresource: int = 0,
    source_alpha: Literal['straight', 'premultiplied'] | None = None,
) -> dict[str, Any]:
    """Preflight several deliverables from the same source image or subresource in one export plan.

    Provide distinct absolute output paths. Each extension selects its encoder. For example, keep
    a full-size RGBA PNG and add a WebP with settings.scale_divisor=4. For an RGB JPEG from RGBA,
    explicitly select drop or composite and allow_lossy. Review get_image_plan before submitting.
    """
    if not 1 <= len(variants) <= MAX_EXPORT_ITEMS:
        raise ValueError('Select between 1 and 4096 outputs per plan.')
    paths = [Path(v.output) for v in variants]
    if not Path(input).is_absolute() or not all(path.is_absolute() for path in paths):
        raise ValueError('Choose absolute paths for the input and every output.')
    first_by_path = {}
    for number, path in enumerate(paths, start=1):
        first = first_by_path.setdefault(_normalize_destination_key(path), number)
        if first != number:
            raise ValueError(f'Variants {first} and {number} both target {path_label(path)}. '
                             'Choose a distinct output path for each variant.')
    caps = await get_image_capabilities()
    if 'error' in caps:
        return caps
    info = await inspect_image(input, subresource, offset=subresource, limit=1)
    if 'error' in info:
        return info
    items = [variant.plan_item(caps, info, input, subresource, source_alpha) for variant in variants]
    return await create_image_plan(items)


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_image_conversion(
    input: str, output: str, subresource: int = 0,
    alpha_action: Literal['preserve', 'drop', 'composite'] = 'preserve',
    source_alpha: Literal['straight', 'premultiplied'] | None = None,
    allow_lossy: bool = False, quality: int = 90,
    output_scalar: Literal['uint8', 'uint16', 'half', 'float32'] | None = None,
    quantization: Literal['reject_loss', 'clamp_round'] = 'reject_loss',
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip',
    settings: ImageExportSettings | None = None,
) -> dict[str, Any]:
    """Preflight one image using its real channel names and the output filename's format.

    Preserves alpha and precision by default. For RGB JPEG from RGBA, choose
    alpha_action='drop' or 'composite' and allow_lossy=true. If the source alpha mode is unknown,
    specify source_alpha from its provenance. Use settings for resize, channels,
    background_linear, transfer, exposure and encoder settings. With composite,
    specify output_scalar and a rounding policy for integer results. Choose
    srgb_to_srgb for sRGB pixels on a linear RGB background. Review via get_image_plan.
    """
    caps = await get_image_capabilities()
    if 'error' in caps:
        return caps
    info = await inspect_image(input, subresource, limit=1)
    if 'error' in info:
        return info
    variant = ImageOutputVariant(output=output, alpha_action=alpha_action, allow_lossy=allow_lossy,
                                 quality=quality, output_scalar=output_scalar, quantization=quantization,
                                 conflict=conflict, settings=settings)
    return await create_image_plan([variant.plan_item(caps, info, input, subresource, source_alpha)])


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_image_batch(
    inputs: list[str], output_directory: str, output_extension: str,
    subresource: int = 0, alpha_action: Literal['preserve', 'drop', 'composite'] = 'preserve',
    source_alpha: Literal['straight', 'premultiplied'] | None = None,
    allow_lossy: bool = False, quality: int = 90,
    output_scalar: Literal['uint8', 'uint16', 'half', 'float32'] | None = None,
    quantization: Literal['reject_loss', 'clamp_round'] = 'reject_loss',
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip',
    settings: ImageExportSettings | None = None,
    name_template: str | None = None, source_root: str | None = None,
) -> dict[str, Any]:
    """Preflight 1–4096 selected images in one plan, using each image's actual channels.

    Pass absolute input paths (e.g. selected from get_image_discovery), an existing
    authorized output directory and a target extension such as .tif. Outputs keep
    their input stems by default. name_template accepts {name}, {index} (1-based) and {ext}.
    Set source_root to preserve relative subdirectories below that input root, including
    identically named files in different folders. Without it outputs share one directory.
    settings applies the same resize, channel, colour and encoder choices to each
    input. The background applies only to inputs with alpha.
    No outputs are written until the reviewed plan is submitted via submit_image_job.
    """
    caps = await get_image_capabilities()
    if 'error' in caps:
        return caps
    extension = output_extension.strip().lower().removeprefix('.')
    target = image_target(extension, caps)
    destinations = batch_destinations(inputs, output_directory, extension, conflict, name_template, source_root)
    options = (settings or ImageExportSettings()).native_options(target, alpha_action)
    items = []
    for path, destination in zip(inputs, destinations):
        info = await inspect_image(path, subresource, limit=1)
        item = image_plan_item(info, path, str(destination), target, subresource, alpha_action, source_alpha,
                               allow_lossy, quality, output_scalar, quantization, conflict, options)
        if 'error' in item:
            return dict(item, input=path)
        if source_root is not None:
            item['output_tree_root'] = output_directory
        items.append(item)
    return await batch_plan(items, name_template, extension)


class SubresourceFilter(BaseModel):
    """Match all supplied fields against the native subresource inventory (zero-based)."""
    model_config = ConfigDict(extra='forbid')
    mip: int | None = Field(default=None, ge=0)
    array_layer: int | None = Field(default=None, ge=0)
    cube_face: int | None = Field(default=None, ge=0, le=5)
    depth_slice: int | None = Field(default=None, ge=0)
    part_name: str | None = None


def filename_part(value, fallback):
    return re.sub(r'[<>:"/\\|?*\x00-\x1f]', '_', value)[:48].strip(' .') or fallback


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_image_channels(
    input: str, output_directory: str, output_extension: str = 'png',
    channel_names: list[str] | None = None, subresource: int = 0,
    output_scalar: Literal['uint8', 'uint16', 'half', 'float32'] | None = None,
    quantization: Literal['reject_loss', 'clamp_round'] = 'reject_loss',
    window: Literal['preserve', 'selected_data'] = 'preserve',
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip',
    name_template: str | None = None,
) -> dict[str, Any]:
    """Export each selected image channel to its own file in one reviewed plan.

    Use the exact case-sensitive names from inspect_image, or omit channel_names for all
    channels of the selected subresource. PNG/TIFF store one grayscale plane. EXR retains
    its original channel name. Samples are treated as data (including alpha); colour profiles
    are dropped. Native preflight checks the scalar, quantization and window policy.
    Default filenames include the source channel index and a safe channel label.
    name_template accepts {name}, {index} (1-based output order), {channel} and {ext}.
    """
    source, directory = Path(input), Path(output_directory)
    if not source.is_absolute() or not directory.is_absolute() or subresource < 0:
        raise ValueError('Choose absolute paths and a non-negative subresource index.')
    extension = output_extension.strip().lower().removeprefix('.')
    if extension not in ('png', 'tif', 'tiff', 'exr'):
        raise ValueError('Choose PNG, TIFF or EXR for single-channel output.')
    info = await inspect_image(input, subresource, offset=subresource, limit=1)
    if 'error' in info:
        return info
    if 'selected_channels' not in info:
        raise ValueError('Channel export requires an image input.')
    indices = {channel['name']: index for index, channel in enumerate(info['selected_channels'])}
    selected = list(indices) if channel_names is None else channel_names
    if not selected or len(set(selected)) != len(selected) or any(name not in indices for name in selected):
        raise ValueError('Choose distinct channel names from the selected subresource.')
    target = 'tiff' if extension == 'tif' else extension
    stem = filename_part(source.stem, 'image')
    if info['total'] > 1:
        stem += f'-entry-{subresource:04d}'
    items = []
    for name in selected:
        label = filename_part(name, 'channel')
        output = directory / f'{stem}-ch{indices[name]:03d}-{label}.{extension}'
        options = {'channels': [{'source': name, 'destination': name if target == 'exr' else 'Y'}],
                   'meaning': 'data', 'metadata': 'drop', 'window': window}
        action = 'drop' if 'A' in indices and name != 'A' else 'preserve'
        items.append(image_plan_item(info, input, str(output), target, subresource, action, None,
                                     False, 90, output_scalar, quantization, conflict, options))
    return await batch_plan(items, name_template, extension, channel_names=selected)


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_image_subresources(
    input: str, output_directory: str, output_extension: str, indices: list[int] | None = None,
    match: SubresourceFilter | None = None,
    alpha_action: Literal['preserve', 'drop', 'composite'] = 'preserve',
    source_alpha: Literal['straight', 'premultiplied'] | None = None,
    allow_lossy: bool = False, quality: int = 90,
    output_scalar: Literal['uint8', 'uint16', 'half', 'float32'] | None = None,
    quantization: Literal['reject_loss', 'clamp_round'] = 'reject_loss',
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip', settings: ImageExportSettings | None = None,
    name_template: str | None = None,
) -> dict[str, Any]:
    """Preflight separate files for selected entries of a DDS, multipart EXR or other indexed image.

    Supply distinct indices from inspect_image, or match native descriptor fields, e.g.
    match={'array_layer': 1, 'mip': 0} for a DDS cube array, or {'part_name': 'depth'} for EXR.
    Omit both for all entries (1–4096 results). Default filenames retain the original index.
    name_template accepts {name}, {index} (1-based output order), and {ext}. Channel mapping,
    precision and alpha handling follow plan_image_conversion and are checked per selected entry.
    """
    directory, source = Path(output_directory), Path(input)
    if not directory.is_absolute() or not source.is_absolute():
        raise ValueError('Choose absolute input and output directory paths.')
    if indices is not None:
        if match is not None or not 1 <= len(indices) <= MAX_EXPORT_ITEMS or min(indices) < 0 or len(set(indices)) != len(indices):
            raise ValueError('Choose 1–4096 distinct non-negative indices, or use a descriptor filter.')
    caps = await get_image_capabilities()
    if 'error' in caps:
        return caps
    extension = output_extension.strip().lower().removeprefix('.')
    target = image_target(extension, caps)
    options = (settings or ImageExportSettings()).native_options(target, alpha_action)
    first = indices[0] if indices else 0
    inventory_only = indices is None and caps.get('subresource_inventory', False)
    info = await inspect_image(input, first, offset=first, limit=100 if indices is None else 1, inventory_only=inventory_only)
    if 'error' in info:
        return info
    if 'subresources' not in info:
        raise ValueError('Choose an image input.')
    digest = info['input']['sha256']
    if indices is None:
        fields = match.model_dump(exclude_none=True) if match else {}
        indices = []
        page = info
        while True:
            indices.extend(s['index'] for s in page['subresources'] if all(s[k] == v for k, v in fields.items()))
            if len(indices) > MAX_EXPORT_ITEMS:
                raise ValueError('More than 4096 subresources match. Narrow the filter or select explicit indices.')
            if page['next_offset'] is None:
                break
            page = await inspect_image(input, first, offset=page['next_offset'], limit=100, inventory_only=inventory_only)
            if 'error' in page:
                return page
            if page['input']['sha256'] != digest:
                raise ValueError('Image changed while reading its subresources. Inspect it again.')
        if not indices:
            raise ValueError('No subresources match the supplied fields.')
    items = []
    for index in indices:
        selected = info if index == first and not inventory_only else await inspect_image(input, index, offset=index, limit=1)
        if 'error' in selected:
            return selected
        if selected['input']['sha256'] != digest:
            raise ValueError('Image changed while reading its subresources. Inspect it again.')
        output = directory / f'{source.stem}-entry-{index:04d}.{extension}'
        items.append(image_plan_item(selected, input, str(output), target, index, alpha_action, source_alpha,
                                     allow_lossy, quality, output_scalar, quantization, conflict, options))
    return await batch_plan(items, name_template, extension)


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_gif_frames(
    input: str, output_directory: str, first_frame: int = 0, frame_count: int | None = None,
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip',
    name_template: str | None = None,
) -> dict[str, Any]:
    """Plan composited PNGs from consecutive GIF frames. Frame indices start at zero.

    Omit frame_count to select all remaining frames if at most 4096. For longer
    sequences choose explicit ranges. Default filenames retain source indices across plans.
    name_template accepts {name}, {index} (1-based output order), and {ext}.
    Inspect the plan and acknowledge the reported single-frame losses before submitting.
    """
    return await animation_frame_plan(input, output_directory, first_frame, frame_count, 1,
                                      conflict, name_template, gif_only=True)


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_animation_frames(
    input: str, output_directory: str, first_frame: int = 0, frame_count: int | None = None,
    frame_step: int = 1, conflict: Literal['skip', 'rename', 'overwrite'] = 'skip',
    name_template: str | None = None,
) -> dict[str, Any]:
    """Plan full-canvas PNGs from animated WebP or GIF, preserving transparency.

    Source frames are zero-based. frame_count counts output files. With first_frame=1,
    frame_step=2 and frame_count=3, export frames 1, 3 and 5. Omit frame_count to select
    all remaining sampled frames (up to 4096). Default names retain the source frame index.
    A custom {index} is the one-based output order. Review and submit via submit_image_job.
    """
    return await animation_frame_plan(input, output_directory, first_frame, frame_count, frame_step,
                                      conflict, name_template, gif_only=False)


async def animation_frame_plan(input, output_directory, first_frame, frame_count, frame_step,
                               conflict, name_template, *, gif_only):
    source, directory = Path(input), Path(output_directory)
    if not source.is_absolute() or not directory.is_absolute():
        raise ValueError('Choose absolute input and output directory paths.')
    if frame_step < 1:
        raise ValueError('frame_step must be at least 1.')
    if first_frame < 0 or (frame_count is not None and not 1 <= frame_count <= MAX_EXPORT_ITEMS):
        raise ValueError('Choose a non-negative first_frame and 1–4096 frames per plan.')
    info = await inspect_image(input, subresource=first_frame, offset=first_frame, limit=1)
    if 'error' in info:
        return info
    metadata = info.get('metadata', {})
    if metadata.get('container') != 'gif':
        if gif_only:
            raise ValueError('Choose a GIF input for frame export.')
        if info.get('adapter') != 'libwebp' or 'frame_count' not in metadata:
            raise ValueError('Choose an animated WebP or GIF for frame export.')
    if 'frame_count' not in metadata:
        raise ValueError(metadata.get('scope', 'This host does not expose a frame index.'))
    remaining = len(range(first_frame, info['total'], frame_step))
    count = remaining if frame_count is None else frame_count
    if not 1 <= count <= min(remaining, MAX_EXPORT_ITEMS):
        raise ValueError(f'{remaining} frames remain. Select a range of at most 4096 available frames.')
    names = [channel['name'] for channel in info['selected_channels']]
    options = {'target': 'png', 'channels': [{'source': n, 'destination': n} for n in names],
               'source_alpha': info['alpha']}
    if 'A' in names:
        options['alpha_channel'] = 'A'
    items = [
        {'input': input, 'output': str(directory / f'{source.stem}-frame-{i:04d}.png'),
         'options': dict(options, subresource=i), 'conflict': conflict}
        for i in range(first_frame, first_frame + count * frame_step, frame_step)
    ]
    return await batch_plan(items, name_template, 'png')


FbxAxes = Literal['source', 'maya', 'houdini', 'unreal', '3ds-max', 'cinema4d', 'blender', 'unity']
FbxUnit = Literal['source', 'cm', 'm', 'mm', 'in']
FbxPairing = Literal['strict-records', 'reference-skeleton']
FbxBakePolicy = Literal['bounded', 'strict']


def bake_options(is_psa, policy, memory, subdivisions):
    if not is_psa and any(value is not None for value in (policy, memory, subdivisions)):
        raise ValueError('Bake controls require a PSA animation.')
    # Declare the fallback in the plan so a submitter must acknowledge it.
    # Raw direct jobs keep the native strict target.
    options = {'bake_policy': policy or 'bounded'} if is_psa else {}
    if memory is not None:
        if not 1 <= memory <= 4096:
            raise ValueError('bake_memory_mib must be 1..4096 within the host limit.')
        options['bake_memory_mib'] = memory
    if subdivisions is not None:
        if not 1 <= subdivisions <= 16384 or subdivisions & (subdivisions - 1):
            raise ValueError('max_sample_subdivisions must be a power of two from 1 to 16384.')
        options['max_sample_subdivisions'] = subdivisions
    return options


def fbx_options(input, axes, unit, include_mesh, animation, reference, pairing_policy=None, companion=None):
    options = {'target': 'fbx', 'output_axes': axes, 'output_unit': unit, 'include_mesh': include_mesh}
    ext = Path(input).suffix.lower()
    if ext in ('.psk', '.pskx', '.psa'):
        options['coordinates'] = 'actorx-z-up-x-forward-rh-cm'
    if animation is not None and (ext not in ('.psk', '.pskx') or Path(animation).suffix.lower() != '.psa'):
        raise ValueError('Choose a PSA animation for a PSK/PSKX input.')
    if reference is not None and (ext != '.psa' or Path(reference).suffix.lower() not in ('.psk', '.pskx')):
        raise ValueError('Choose a PSK/PSKX reference for a PSA input.')
    if pairing_policy is not None or companion is not None:
        if not (reference or animation):
            raise ValueError('A pairing policy or track config requires a paired PSA animation and PSK/PSKX reference.')
        if pairing_policy is not None:
            options['pairing_policy'] = pairing_policy
        if companion is not None:
            options['companion'] = companion
    if animation is not None:
        options['animation'] = animation
    if reference is not None:
        options['reference'] = reference
    return options


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_fbx_export(
    input: str, output: str, output_axes: FbxAxes = 'source', output_unit: FbxUnit = 'source',
    include_mesh: bool = True, clip_ids: list[str] | None = None,
    animation: str | None = None, reference: str | None = None, abc_sample: int | None = None,
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip',
    pairing_policy: FbxPairing | None = None, companion: str | None = None,
    bake_policy: FbxBakePolicy | None = None, bake_memory_mib: int | None = None,
    max_sample_subdivisions: int | None = None,
) -> dict[str, Any]:
    """Convert a model or animation to FBX: preflight one export with optional output axes and units.

    Use inspect_model for stable clip IDs. PSA animations default to all clips as separate stacks.
    Pair PSK/PSKX with animation=PSA, or PSA with reference=PSK/PSKX. Pairing is strict by default.
    Choose reference-skeleton to use the matched PSK hierarchy and bind pose when PSA records differ.
    An explicit companion track config overrides the PSA's same-name .config. For Alembic
    choose a zero-based sample for a static mesh. PSA: bounded (default) audits at 0.0005,
    allowing up to 0.002 only after loss approval; strict forbids relaxation. Optional
    bake_memory_mib (1..4096) and max_sample_subdivisions (power of two <=16384).
    Mixed frame rates share the first clip's timeline. For large rigs or independent
    timelines, use plan_fbx_clips. Review get_image_plan before submit_image_job.
    """
    if Path(output).suffix.lower() != '.fbx':
        raise ValueError('Choose an .fbx output filename.')
    source_ext = Path(input).suffix.lower()
    if abc_sample is not None and source_ext != '.abc':
        raise ValueError('abc_sample selects a frame from an .abc input.')
    options = fbx_options(input, output_axes, output_unit, include_mesh, animation, reference, pairing_policy, companion)
    is_psa = source_ext == '.psa' or animation is not None
    options.update(bake_options(is_psa, bake_policy, bake_memory_mib, max_sample_subdivisions))
    if clip_ids is None and is_psa:
        inventory = await inspect_model(animation or input)
        if 'error' in inventory:
            return inventory
        if not inventory.get('clips'):
            raise ValueError('The selected PSA contains no exportable animation clips.')
        clip_ids = [clip['id'] for clip in inventory['clips']]
    if clip_ids is not None:
        options['clip_ids'] = clip_ids
    if abc_sample is not None:
        options['abc_sample'] = abc_sample
    return await create_model_export_plan([{'input': input, 'output': output, 'options': options, 'conflict': conflict}])


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_abc_samples(
    input: str, output_directory: str, first_sample: int = 0, sample_count: int | None = None,
    stride: int = 1, output_axes: FbxAxes = 'source', output_unit: FbxUnit = 'source',
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip', name_template: str | None = None,
) -> dict[str, Any]:
    """Preflight one static polygon FBX per selected Alembic sample in a single plan.

    Starting at zero-based first_sample, take every stride-th sample. sample_count is
    the number of output files; omit it to continue through the last reachable sample.
    Default filenames include the original sample index. Templates support {name},
    {index} (1-based output order), {clip} (frameN, original sample N) and {ext}.
    Review per-sample times and losses with get_image_plan before submitting.
    """
    source, directory = Path(input), Path(output_directory)
    if not source.is_absolute() or source.suffix.lower() != '.abc' or not directory.is_absolute():
        raise ValueError('Choose an absolute .abc path and an absolute output directory.')
    if first_sample < 0 or stride < 1 or (sample_count is not None and not 1 <= sample_count <= MAX_EXPORT_ITEMS):
        raise ValueError('Choose a non-negative first sample, a positive stride and 1–4096 outputs.')
    inventory = await inspect_model(input)
    if 'error' in inventory:
        return inventory
    abc = inventory.get('source_metadata', {}).get('abc', {})
    if not inventory.get('has_mesh') or first_sample >= abc.get('samples', 0):
        raise ValueError('Choose an available timeline sample from a polygon cache.')
    available = 1 + (abc['samples'] - 1 - first_sample) // stride
    count = available if sample_count is None else sample_count
    if count > min(available, MAX_EXPORT_ITEMS):
        raise ValueError(f'{available} samples are available at this stride. Select at most 4096 within the timeline.')
    base = fbx_options(input, output_axes, output_unit, True, None, None)
    base['abc_source_sha256'] = inventory['input']['sha256']
    indices = range(first_sample, first_sample + count * stride, stride)
    items = [{'input': input, 'output': str(directory / f'{source.stem}-sample-{i:04d}.fbx'),
              'options': dict(base, abc_sample=i), 'conflict': conflict} for i in indices]
    return await batch_plan(items, name_template, 'fbx', [f'frame{i}' for i in indices])


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_fbx_batch(
    inputs: list[str] | None = None, *, output_directory: str, output_axes: FbxAxes = 'source', output_unit: FbxUnit = 'source',
    include_animations: bool = True, abc_sample: int | None = None,
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip',
    reference: str | None = None, pairing_policy: FbxPairing | None = None,
    name_template: str | None = None, source_root: str | None = None,
    bake_policy: FbxBakePolicy | None = None, bake_memory_mib: int | None = None,
    max_sample_subdivisions: int | None = None,
    source_format: Literal['psk', 'pskx', 'fbx', 'obj', 'pmx', 'gltf', 'glb', 'vrm'] | None = None,
    recursive: bool = False, page_size: int = 256, page_offset: int = 0,
    membership_digest: str | None = None,
) -> dict[str, Any]:
    """Batch convert models to FBX: preflight one file per source using shared axes and units.

    Includes meshes and, by default, every embedded animation as a separate stack.
    For static meshes set include_animations=false. Either supply inputs, or omit inputs and
    give source_root + source_format (e.g. psk) to page a directory, optionally recursive.
    Use separate input/output trees. Each page (1..512, default 256) is one reviewable plan.
    Continue with directory_page.next_offset as page_offset and its membership_digest until
    next_offset is null. If files are added or removed, restart at zero with conflict=skip.
    Directory pages preserve relative paths; custom name_template requires explicit inputs.
    Optional bake controls apply only to PSA inputs (same as plan_fbx_export).
    For ABC inputs specify the zero-based sample to bake as static geometry.
    Select paths from discover_export_sources. name_template accepts {name}, {index} (1-based), {ext},
    and {clip} for a single clip, model-only output (model), or ABC sample (frameN).
    For PSA animations supply a shared PSK/PSKX reference and optional pairing_policy.
    Each PSA uses its own same-name .config. Other selected models keep their own skeleton.
    Use plan_fbx_export for an explicit track config, selected clip IDs or animation-only output.
    The native plan reports format-specific losses and dependencies before approval.
    Set source_root to keep its relative directory structure under the existing output directory.
    """
    directory_page = None
    if inputs is None:
        if not source_root or not source_format or include_animations or name_template is not None:
            raise ValueError('Provide inputs, or use source_root, source_format and include_animations=false without a template.')
        root, output = Path(source_root), Path(output_directory)
        if (not root.is_absolute() or not output.is_absolute() or '..' in root.parts or '..' in output.parts or
                root.is_relative_to(output) or output.is_relative_to(root)):
            raise ValueError('Directory batches need separate, absolute input and output trees.')
        if not 1 <= page_size <= 512 or page_offset < 0 or (page_offset and not membership_digest):
            raise ValueError('Use page_size 1..512 and the returned membership_digest for subsequent pages.')
        page = dict(format=source_format, offset=page_offset, limit=page_size)
        if membership_digest is not None:
            page['membership_digest'] = membership_digest
        directory_page = await native_request(dict(version=1, operation='discover', source_kind='model',
                                                   directory=source_root, recursive=recursive, mesh_page=page))
        if 'error' in directory_page:
            return directory_page
        inputs = directory_page.pop('files')
    elif source_format is not None or recursive or page_offset or membership_digest is not None or page_size != 256:
        raise ValueError('Directory paging parameters cannot be combined with explicit inputs.')
    destinations = batch_destinations(inputs, output_directory, 'fbx', conflict, name_template, source_root)
    has_abc = any(Path(path).suffix.lower() == '.abc' for path in inputs)
    if has_abc != (abc_sample is not None) or (has_abc and abc_sample < 0):
        raise ValueError('Specify a non-negative abc_sample only when the selection contains an ABC file.')
    has_psa = any(Path(path).suffix.lower() == '.psa' for path in inputs)
    controls_psa = bake_options(has_psa, bake_policy, bake_memory_mib, max_sample_subdivisions)
    if has_psa and not include_animations:
        raise ValueError('PSA contains animation. Enable include_animations or remove the PSA inputs.')
    if reference is not None and not has_psa:
        raise ValueError('A shared reference requires at least one PSA input.')
    if pairing_policy is not None and not reference:
        raise ValueError('Choose a PSK/PSKX reference for the pairing policy.')
    items = []
    clip_names = []
    for path, output in zip(inputs, destinations):
        ext = Path(path).suffix.lower()
        options = fbx_options(path, output_axes, output_unit, True, None,
                              reference if ext == '.psa' else None, pairing_policy if ext == '.psa' else None)
        label = 'model'
        if ext == '.abc':
            label = f'frame{abc_sample}'
            options['abc_sample'] = abc_sample
        # These formats cannot contain embedded animation clips. Their native
        # preflight still validates the actual format and every dependency.
        elif include_animations and ext not in ('.psk', '.pskx', '.obj', '.pmx'):
            if ext == '.psa':
                options.update(controls_psa)
            inventory = await inspect_model(path)
            if 'error' in inventory:
                return dict(inventory, input=path)
            if 'clips' not in inventory:
                raise ValueError('Expected a model or animation input: ' + path)
            if inventory['clips']:
                clips = inventory['clips']
                label = (clips[0]['name'] or 'clip') if len(clips) == 1 else None
                options['clip_ids'] = [clip['id'] for clip in clips]
        if ext != '.abc' and (not include_animations or ext in ('.psk', '.pskx', '.obj', '.pmx')):
            options['static_mesh'] = True
        clip_names.append(label)
        item = {'input': path, 'output': str(output), 'options': options, 'conflict': conflict}
        if source_root is not None:
            item['output_tree_root'] = output_directory
        items.append(item)
    response = await batch_plan(items, name_template, 'fbx', clip_names)
    if directory_page is not None and 'plan_id' in response:
        response['directory_page'] = directory_page
    return response


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def plan_fbx_clips(
    input: str, output_directory: str, clip_ids: list[str] | None = None,
    output_axes: FbxAxes = 'source', output_unit: FbxUnit = 'source', include_mesh: bool = True,
    animation: str | None = None, reference: str | None = None,
    conflict: Literal['skip', 'rename', 'overwrite'] = 'skip',
    pairing_policy: FbxPairing | None = None, companion: str | None = None,
    name_template: str | None = None, clips_per_file: int = 1,
    bake_policy: FbxBakePolicy | None = None, bake_memory_mib: int | None = None,
    max_sample_subdivisions: int | None = None,
) -> dict[str, Any]:
    """Preflight animation exports in an existing authorized output directory.

    One file per clip by default. For large rigs choose clips_per_file (1..4096)
    to split into bounded parts in source order, starting a new file when FPS changes.
    All parts are reviewed together and committed independently. Optional PSA bake controls
    are the same as plan_fbx_export.

    Omit clip_ids for all source clips (maximum 4096 per plan), or select IDs from
    inspect_model. Default filenames include the original clip index so duplicate names
    stay distinct. Override with name_template using {name}, {index} (1-based selected
    output order), {clip}, and {ext}. Paired ActorX inputs accept the same pairing_policy and companion config
    as plan_fbx_export. Inspect get_image_plan for destinations and losses before submitting.
    """
    directory = Path(output_directory)
    if not directory.is_absolute():
        raise ValueError('Choose an absolute output directory.')
    if not 1 <= clips_per_file <= MAX_EXPORT_ITEMS:
        raise ValueError('clips_per_file must be 1..4096.')
    inventory = await inspect_model(animation or input)
    if 'error' in inventory:
        return inventory
    clips = inventory.get('clips', [])
    selected = {c['id'] for c in clips} if clip_ids is None else set(clip_ids)
    if not 1 <= len(selected) <= MAX_EXPORT_ITEMS:
        raise ValueError('Select between 1 and 4096 source clips per plan.')
    if clip_ids is not None and (len(selected) != len(clip_ids) or selected.difference(c['id'] for c in clips)):
        raise ValueError('Use distinct clip IDs from inspect_model.')
    source = filename_part(Path(input).stem, 'clip')
    base = fbx_options(input, output_axes, output_unit, include_mesh, animation, reference, pairing_policy, companion)
    items = []
    clip_names = []
    base.update(bake_options(Path(animation or input).suffix.lower() == '.psa',
                             bake_policy, bake_memory_mib, max_sample_subdivisions))
    parts = []
    for index, clip in enumerate(clips, 1):
        if clip['id'] not in selected:
            continue
        if (not parts or len(parts[-1]) == clips_per_file or
                parts[-1][0][1].get('fps') != clip.get('fps')):
            parts.append([])
        parts[-1].append((index, clip))
    for part in parts:
        index, first = part[0]
        label = first['name'] or 'clip'
        if len(part) == 1:
            options = dict(base, clip_id=first['id'])
        else:
            label = f"{label}-through-{part[-1][0]:02d}"
            options = dict(base, clip_ids=[clip['id'] for _, clip in part])
        clip_names.append(label)
        name = f"{source}-{index:02d}-{filename_part(label, 'clip')}.fbx"
        items.append({'input': input, 'output': str(directory / name), 'conflict': conflict,
                      'options': options})
    return await batch_plan(items, name_template, 'fbx', clip_names)


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def create_image_plan(items: list[dict[str, Any]]) -> dict[str, Any]:
    """Queue immutable batch preflight; writes journal records but no destination images.

    Each item requires input, output, options and optional conflict=skip/rename/overwrite.
    Image options require target and explicit channels [{source,destination}]; preserve/reject-loss
    defaults apply. Mixed image/model plans are supported: model items use target='fbx'
    and the options documented by create_model_export_plan, without image channels.
    Query get_image_plan until ready, review every page and its losses,
    then submit the returned approval_digest. Up to 4096 items in one bounded (one MiB) request.
    """
    return await native_request({'version': 1, 'operation': 'create_plan', 'items': items})


@batch_tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def get_image_plan(plan_id: str, offset: int = 0, limit: int = 100, summary_only: bool = False,
                         outputs_only: bool = False,
                         output_action: Literal['create', 'rename', 'skip', 'overwrite'] | None = None) -> dict[str, Any]:
    """Review image or FBX export preflight, output paths and losses before approval.

    summary_only reports item states, losses by code, errors and planned create/rename/skip/overwrite
    outcomes. Counts reflect completed preflights so far. Each category includes its affected item
    count and first_index; pass that index as offset with limit=1 to inspect an example.
    outputs_only returns input, requested and resolved paths, status and planned action. Rows without
    a preflight have null output and action. Optionally filter these rows by output_action.
    total and next_offset refer to matching rows, plan_total and zero-based index to the original plan.
    Use an output row's index as offset in the default detail view to review its losses or error.
    Only ready plans can be submitted. Output outcomes reflect the filesystem at preflight time.
    """
    if summary_only:
        if offset != 0 or limit != 100 or outputs_only or output_action is not None:
            raise ValueError('Use summary_only on its own, without output selection or pagination.')
        return await native_request(dict(version=1, operation='get_plan_summary', id=plan_id))
    query = dict(version=1, operation='get_plan_outputs' if outputs_only else 'get_plan',
                 id=plan_id, offset=offset, limit=limit)
    if output_action is not None:
        if not outputs_only:
            raise ValueError('Set outputs_only to filter planned output actions.')
        query['output_action'] = output_action
    return await native_request(query)


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=True, idempotentHint=True, openWorldHint=False))
async def submit_image_job(plan_id: str, approval_digest: str, idempotency_key: str, acknowledge_losses: bool = False) -> dict[str, Any]:
    """Submit an approved image or FBX export plan. Reusing the same key and arguments returns the original job, including after restart; differing arguments conflict.

    Input changes are rejected per item at execution. Explicit loss acknowledgement is
    required if preflight reports any loss. Client disconnect does not cancel jobs.
    """
    return await native_request({'version': 1, 'operation': 'submit', 'plan_id': plan_id,
        'approval_digest': approval_digest, 'idempotency_key': idempotency_key, 'acknowledge_losses': acknowledge_losses})


@batch_tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def get_image_job(job_id: str, offset: int = 0, limit: int = 100, summary_only: bool = False) -> dict[str, Any]:
    """Read image or FBX job status, committed paths, hashes and item outcomes. Set summary_only to poll state and counts across all items."""
    if summary_only:
        if offset != 0 or limit != 100:
            raise ValueError('Use either summary_only or item pagination.')
        return await native_request(dict(version=1, operation='get_job_progress', id=job_id))
    return await native_request({'version': 1, 'operation': 'get_job', 'id': job_id, 'offset': offset, 'limit': limit})


@batch_tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def list_image_jobs(offset: int = 0, limit: int = 100, kind: Literal['job', 'plan'] = 'job') -> dict[str, Any]:
    """Rediscover exports after reconnecting to the same scope. Use kind=plan to recover preflight IDs.
    Resume polling get_image_plan or get_image_job with the original ID, without resubmitting.
    """
    request = {'version': 1, 'operation': 'list_jobs', 'offset': offset, 'limit': limit}
    if kind == 'plan':
        request['kind'] = kind
    return await native_request(request)


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def set_export_job_paused(job_id: str, paused: bool) -> dict[str, Any]:
    """Pause or resume a submitted image or FBX export, including a desktop conversion group.

    Pausing takes effect between files. Check get_image_job(summary_only=true) for the
    actual state. Resume the same job with paused=false. Committed files are retained.
    """
    return await native_request(dict(version=1, operation='pause' if paused else 'resume', id=job_id))


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, idempotentHint=True, openWorldHint=False))
async def cancel_image_work(work_id: str, kind: str = 'job') -> dict[str, Any]:
    """Request cancellation of a job or plan. Accepted means requested, not stopped; query until terminal. Committed outputs are retained."""
    return await native_request({'version': 1, 'operation': 'cancel', 'id': work_id, 'kind': kind})


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def retry_image_plan(job_id: str | None = None, plan_id: str | None = None) -> dict[str, Any]:
    """Create a fresh preflight after interruption. Pass exactly one ID.

    job_id retries only unfinished/failed/cancelled items of a terminal job.
    plan_id restarts the full read-only preflight only if its worker was interrupted.
    Never automatically resubmit. Review and approve the new plan. Interrupted items may
    have an uncertain output outcome. A normal stdio reconnect needs only polling.
    """
    if (job_id is None) == (plan_id is None):
        raise ValueError('Provide either a job_id or an interrupted plan_id.')
    if plan_id is not None:
        return await native_request(dict(version=1, operation='retry_plan', id=plan_id, kind='plan'))
    return await native_request({'version': 1, 'operation': 'retry_plan', 'id': job_id})


@server.tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def inspect_model(input: str) -> dict[str, Any]:
    """Inspect supported model source structure and stable animation clip IDs for FBX export.

    Does not inherit preview root lock. Query capabilities.model_export for actual formats.
    """
    return await native_request({'version': 1, 'operation': 'inspect', 'input': input})


@batch_tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=False, openWorldHint=False))
async def create_model_export_plan(items: list[dict[str, Any]]) -> dict[str, Any]:
    """Preflight FBX export through the shared durable job service, up to 4096 explicit outputs within one MiB.

    Each item: input, output, conflict=skip/rename/overwrite, options.
    options: target='fbx'. PSK/PSKX/PSA additionally require
    coordinates='actorx-z-up-x-forward-rh-cm'; other inputs use source conventions.
    OBJ/glTF/GLB/FBX/PMX/VRM share this interface when listed in capabilities.
    For multi-animation FBX splitting, inspect the source, then create one item
    per clip_id. Each clip keeps its original time interval.
    Optional output_axes: source/maya/houdini/unreal/3ds-max/cinema4d/blender/unity;
    output_unit: source/cm/m/mm/in. Defaults preserve explicit source convention.
    PSK/PSKX alone exports a model. PSA requires clip_id from inspect_model.
    Pair PSA with options.reference=PSK/PSKX, or PSK/PSKX with options.animation=PSA.
    PSA automatically uses a same-directory, same-basename .config (requires
    reference PSK/PSKX). Preflight reports applied rules and file snapshot;
    added/changed/deleted configs invalidate the plan. Optional companion overrides
    discovery explicitly. pairing_policy='strict-records' (default)
    or explicitly 'reference-skeleton'; include_mesh=true by default.
    Use clip_id for one clip, or clip_ids=[stable IDs] for multiple independent
    Animation Stacks in one FBX (no concatenation). No retargeting or viewport root lock.
    Use shared get_image_plan, submit_image_job, get_image_job, cancel_image_work,
    retry_image_plan and list_image_jobs for the same plan/job IDs. Review losses before submit.
    """
    return await native_request({'version': 1, 'operation': 'create_plan', 'items': items})


@server.tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def read_texture_pixel(path: str, x: int, y: int, subresource: int = 0) -> dict[str, Any]:
    """Read decoded source channels and interpreted values, before display transforms. Coordinates are zero-based relative to the selected data window. Does not change the active preview."""
    return await native_request(dict(version=1, operation='pixel', input=path, x=x, y=y, subresource=subresource))


@server.tool(annotations=ToolAnnotations(readOnlyHint=True, destructiveHint=False, openWorldHint=False))
async def read_texture_region(path: str, x: int, y: int, width: int, height: int,
                              subresource: int = 0) -> dict[str, Any]:
    """Measure a source rectangle up to 256 x 256 pixels. Coordinates start at (0,0) in the selected data window.
    Each channel reports raw and interpreted finite min/max/mean plus NaN and infinity counts.
    Statistics include transparent pixels and precede display transforms. Empty finite sets return null statistics.
    """
    return await native_request(dict(version=1, operation='region', input=path, subresource=subresource,
                                     x=x, y=y, width=width, height=height))


def desktop_tool(*, read_only=False):
    annotations = ToolAnnotations(readOnlyHint=read_only, destructiveHint=False, openWorldHint=False)
    return server.tool(annotations=annotations) if desktop_enabled else (lambda function: function)


@desktop_tool()
async def open_asset(path: str, window: bool = False) -> dict[str, Any]:
    """Open an authorized video or image. Background sessions open videos paused. Set window=True for a visible player owned by this connection. Attached clients use their existing window."""
    global window_endpoint, window_process
    if window and owned_hosts:
        async with window_lock:
            if window_process is None or window_process.returncode is not None:
                window_endpoint, window_process = await owned_hosts.enter_async_context(scoped_host('--mcp-window'))
            return await native_request(dict(version=1, operation='desktop.open', path=path), endpoint=window_endpoint)
    return await native_request(dict(version=1, operation='desktop.open', path=path))


@desktop_tool(read_only=True)
async def get_window_state(asset_id: str | None = None) -> dict[str, Any]:
    """List displays and read player mode, screen ID, topmost, client/frame geometry in Qt logical pixels. Reading never opens a window. Omit ID to inspect the connection's visible window if present."""
    endpoint = window_endpoint if not asset_id and window_process and window_process.returncode is None else None
    return await native_request(dict(version=1, operation='desktop.window_state', asset_id=asset_id), endpoint=endpoint)


@desktop_tool()
async def control_player_window(asset_id: str, action: Literal['normal', 'fullscreen', 'mini', 'move', 'resize'],
                                screen_id: str | None = None, width: int | None = None, height: int | None = None) -> dict[str, Any]:
    """Set player mode idempotently, move to a screen ID returned by get_window_state, or resize a topmost mini window in logical pixels. Normal restores the pre-mode main window."""
    return await native_request(dict(version=1, operation='desktop.window_control', asset_id=asset_id,
                                    action=action, screen_id=screen_id, width=width, height=height))


@desktop_tool(read_only=True)
async def get_playback_state(asset_id: str) -> dict[str, Any]:
    """Read active video position in seconds, pause, duration, rate, volume and audio/subtitle delays in milliseconds. Includes chapter_count, zero-based chapter (-1 before any chapter), chapter_title and chapter_start in seconds. Position is player state, not physical screen presentation."""
    return await native_request(dict(version=1, operation='desktop.state', asset_id=asset_id))


@desktop_tool()
async def control_video(asset_id: str, action: Literal['play', 'pause', 'seek', 'seek_relative', 'speed', 'volume', 'audio_delay_ms', 'subtitle_delay_ms'],
                        value: float | None = None) -> dict[str, Any]:
    """Play/pause, seek in absolute or signed relative seconds, set speed (0.1–8), volume (0–100), or signed audio/subtitle delay in integer milliseconds (±60000). Positive plays the selected stream later; zero resets its offset."""
    return await native_request(dict(version=1, operation='desktop.control', asset_id=asset_id, action=action, value=value))


@desktop_tool()
async def set_video_toggle(asset_id: str, name: Literal['mute', 'sub-visibility', 'loop-file'], enabled: bool) -> dict[str, Any]:
    """Mute, show subtitles without changing the selected track, or repeat the whole file. Supply the desired state."""
    return await native_request(dict(version=1, operation='desktop.toggle', asset_id=asset_id, name=name, enabled=enabled))


@desktop_tool()
async def video_chapters(asset_id: str, action: Literal['list', 'select'] = 'list', index: int | None = None) -> dict[str, Any]:
    """List titles and start times or seek to a zero-based chapter index. Select returns the playback state at the resulting frame, which can be in the next chapter for a sub-frame interval."""
    return await native_request(dict(version=1, operation='desktop.chapters', asset_id=asset_id, action=action, index=index))


@desktop_tool()
async def step_video_frame(asset_id: str, direction: Literal['previous', 'next']) -> dict[str, Any]:
    """Advance or reverse one frame in a paused video and return the observed player position."""
    return await native_request(dict(version=1, operation='desktop.step', asset_id=asset_id, direction=direction))


@desktop_tool()
async def capture_video_frame(asset_id: str, output: str, subtitles: bool = True,
                              at_seconds: FiniteFloat | None = None) -> dict[str, Any]:
    """Save one frame to a new PNG in an authorized output directory; returns size, dimensions and SHA-256.

    Omit at_seconds to capture the current picture. Supply an absolute timeline time to pause,
    seek with decoder precision and capture in one operation. The player stays paused there.
    Timed captures also return the requested time and settled player position in seconds.
    """
    request = dict(version=1, operation='desktop.capture', asset_id=asset_id, output=output, subtitles=subtitles)
    if at_seconds is not None:
        # An older host must reject timed capture rather than save its current frame.
        request['operation'] = 'desktop.capture_at'
        request['at_seconds'] = at_seconds
    return await native_request(request)


@desktop_tool()
async def export_video_contact_sheet(asset_id: str, output: str, columns: int = 3,
                                     sample_count: int | None = None,
                                     times: list[FiniteFloat] | None = None) -> dict[str, Any]:
    """Write a timestamped PNG grid of source video frames without moving the current player.

    Use 1–16 evenly spaced samples (default 9), or specify absolute times in seconds in display
    order. Columns range from 1 to 4. Each tile records its requested and actual time.
    The authorized output must be new. Tiles exclude player overlays, filters and subtitles.
    """
    request = dict(version=1, operation='desktop.contact_sheet', asset_id=asset_id, output=output, columns=columns)
    if sample_count is not None:
        request['sample_count'] = sample_count
    if times is not None:
        request['times'] = times
    return await native_request(request)


@desktop_tool()
async def video_playlist(asset_id: str, action: Literal['list','select','next','previous'] = 'list',
                         index: int | None = None, offset: int = 0) -> dict[str, Any]:
    """Page the video playlist (100 entries per page), select a zero-based index or navigate. Unavailable cross-folder entries omit the path. Switching returns a new asset_id."""
    return await native_request(dict(version=1, operation='desktop.playlist', asset_id=asset_id, action=action, index=index, offset=offset))


@desktop_tool(read_only=True)
async def list_video_tracks(asset_id: str, type: Literal['audio', 'sub'] | None = None,
                            query: str = '') -> dict[str, Any]:
    """List embedded/external tracks with their player IDs, language, title, and available codec/role details.
    Filter by type or space-separated case-insensitive fragments of language, title, codec or ID.
    The IDs remain valid for select_video_track regardless of filtering. An empty list means no matches.
    """
    if len(query) > 512:
        raise ValueError('Track search query exceeds 512 characters.')
    result = await native_request(dict(version=1, operation='desktop.tracks', asset_id=asset_id))
    if 'error' in result or (type is None and not query.strip()):
        return result
    words = query.casefold().split()
    matches = []
    for track in result['tracks']:
        if type is not None and track['type'] != type:
            continue
        description = ' '.join(str(track[k]) for k in ('id', 'lang', 'title', 'codec') if track.get(k) is not None).casefold()
        if all(word in description for word in words):
            matches.append(track)
    return dict(result, tracks=matches)



@desktop_tool()
async def select_video_track(asset_id: str, type: Literal['audio','sub'], id: int) -> dict[str, Any]:
    """Select a listed track of the given type. ID zero disables that track type."""
    return await native_request(dict(version=1, operation='desktop.track', asset_id=asset_id, type=type, id=id))


@desktop_tool()
async def load_video_subtitle(asset_id: str, path: str) -> dict[str, Any]:
    """Load and select an authorized local SRT, ASS, SSA or VTT (up to 16 MiB). Reuses an already loaded track."""
    return await native_request(dict(version=1, operation='desktop.subtitle', asset_id=asset_id, path=path))


@desktop_tool()
async def video_ab_loop(asset_id: str, action: Literal['set','clear'], a: float | None = None, b: float | None = None) -> dict[str, Any]:
    """Set A and B in absolute seconds, or clear both loop markers."""
    return await native_request(dict(version=1, operation='desktop.loop', asset_id=asset_id, action=action, a=a, b=b))


@desktop_tool()
async def set_video_filter(asset_id: str, name: Literal['brightness','contrast','saturation','sharpen'], value: float) -> dict[str, Any]:
    """Set brightness, contrast or saturation (-100..100 integer), or sharpening (0..2). Zero resets one adjustment; saturation -100 is grayscale."""
    return await native_request(dict(version=1, operation='desktop.filter', asset_id=asset_id, name=name, value=value))


if __name__ == '__main__':
    # FastMCP wraps the binary streams in its own TextIOWrapper. Give it
    # duplicate descriptors so finalizing those wrappers cannot close the
    # process streams that the frozen launcher still flushes on exit.
    process_stdin, process_stdout = sys.stdin, sys.stdout
    with os.fdopen(os.dup(process_stdin.fileno()), 'r', encoding='utf-8') as reader, \
            os.fdopen(os.dup(process_stdout.fileno()), 'w', encoding='utf-8') as writer:
        sys.stdin, sys.stdout = reader, writer
        try:
            server.run(transport='stdio')
        finally:
            sys.stdin, sys.stdout = process_stdin, process_stdout
