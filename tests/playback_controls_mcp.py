"""Packaged localhost walkthrough. No desktop input or window captures."""
import asyncio
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time
import sys
from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client
from desktop_mcp_tests import window_count


async def verify_contact_sheets(call, source, frames):
    # Portrait source with a different solid colour every four seconds.
    args = ['ffmpeg', '-v', 'error']
    for color in ('red', 'lime', 'blue'):
        args += ['-f', 'lavfi', '-i', f'color={color}:s=96x160:r=5:d=4']
    subprocess.run(args + ['-filter_complex', '[0:v][1:v][2:v]concat=n=3:v=1:a=0',
                           '-c:v', 'libx264', '-pix_fmt', 'yuv420p', str(source)], check=True)
    asset_id = (await call('open_asset', path=str(source)))['asset_id']
    async def invoke(name, **kwargs):
        return await call(name, asset_id=asset_id, **kwargs)
    await invoke('control_video', action='pause')
    position = (await invoke('control_video', action='seek', value=6))['position']
    output = frames / '三段场景.png'
    times = [9.2, 1.2, 5.2]
    result = await invoke('export_video_contact_sheet', output=str(output), times=times, columns=2)
    assert (result['width'], result['height'], result['columns']) == (640, 416, 2)
    assert result['bytes'] == output.stat().st_size
    assert hashlib.sha256(output.read_bytes()).hexdigest() == result['output_sha256']
    assert [f['requested_seconds'] for f in result['frames']] == times
    assert all(abs(f['player_position'] - t) < .21 for f, t in zip(result['frames'], times, strict=True))
    rgb = subprocess.check_output(['ffmpeg', '-v', 'error', '-i', str(output), '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'])
    def pixel(x, y):
        p = (y * result['width'] + x) * 3
        return rgb[p:p+3]
    for i, primary in enumerate((2, 0, 1)):
        x, y = (i % 2) * 320, (i // 2) * 208
        center = pixel(x + 160, y + 90)
        assert center[primary] > 170 and sum(center) - center[primary] < 50, center
        assert max(pixel(x + 10, y + 90)) < 8  # Black letterbox beside a portrait frame.
        assert any(min(pixel(xx, yy)) > 200 for yy in range(y + 180, y + 208) for xx in range(x, x+320))
    still = await invoke('get_playback_state')
    assert still['paused'] and still['position'] == position
    for kwargs in ({'sample_count': 0}, {'sample_count': 17}, {'times': []}, {'times': [-1]},
                   {'times': [12]}, {'times': [0], 'sample_count': 1}, {'columns': 0}):
        await invoke('export_video_contact_sheet', output=str(frames/'invalid-sheet.png'), error='invalid_argument', **kwargs)
    assert not (frames/'invalid-sheet.png').exists()
    await invoke('export_video_contact_sheet', output=str(source.parent/'outside.png'), error='out_of_scope')
    await invoke('export_video_contact_sheet', output=str(output), error='conflict')
    assert hashlib.sha256(output.read_bytes()).hexdigest() == result['output_sha256']
    await invoke('control_video', action='play')
    started = time.monotonic()
    default = await invoke('export_video_contact_sheet', output=str(frames/'default-sheet.png'))
    running = await invoke('get_playback_state')
    assert not running['paused'] and position < running['position'] <= position + time.monotonic() - started + .4
    assert (default['width'], default['height']) == (960, 624)
    assert len(default['frames']) == 9
    assert all(abs(f['requested_seconds'] - (i + .5) * 12 / 9) < .001 for i, f in enumerate(default['frames']))

    # Rotated, non-square pixels need both orientation and display-aspect correction.
    wide = source.with_name('wide.mp4')
    rotated = source.with_name('rotated.mp4')
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'color=lime:s=160x96:r=5:d=2',
                    '-vf', 'drawbox=x=0:y=0:w=40:h=96:c=red:t=fill,setsar=2/1',
                    '-c:v', 'libx264', str(wide)], check=True)
    subprocess.run(['ffmpeg', '-v', 'error', '-display_rotation', '90', '-i', str(wide),
                    '-c', 'copy', str(rotated)], check=True)
    rotation = subprocess.check_output(['ffprobe', '-v', 'error', '-show_entries', 'stream_side_data=rotation',
                                        '-of', 'csv=p=0', str(rotated)])
    assert rotation.strip().strip(b',').strip() == b'90', rotation
    previous = asset_id
    asset_id = (await call('open_asset', path=str(rotated)))['asset_id']
    await call('export_video_contact_sheet', asset_id=previous, output=str(frames/'stale.png'), error='input_changed')
    assert not (frames/'stale.png').exists()
    sheet = frames/'rotated.png'
    await invoke('export_video_contact_sheet', output=str(sheet), times=[1])
    def raster(path, filters):
        return subprocess.check_output(['ffmpeg', '-v', 'error', '-i', str(path), '-frames:v', '1',
                                        '-vf', filters, '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-'])
    expected = raster(rotated, 'scale=54:180,pad=320:180:(ow-iw)/2:0')
    actual = raster(sheet, 'crop=320:180:0:0')
    deviation = sum(abs(a-b) for a,b in zip(actual, expected, strict=True)) / len(actual)
    assert deviation < 2, ('rotated anamorphic frame', deviation)

    # A legal input component can exceed the limit once a screenshot suffix is
    # appended. The emoji also straddles the screenshot stem's UTF-8 byte budget.
    long_source = source.with_name('x' * 221 + '🎞' + 'y' * 12 + source.suffix)
    long_source.write_bytes(source.read_bytes())
    deep_output = frames
    while len(str(deep_output)) < 260:
        deep_output /= 'segment-' + 'x' * 40
    deep_output.mkdir(parents=True, exist_ok=True)
    # Capture immediately after open returns. The previous source is green
    # while this source starts red, so this also checks the new source is ready.
    asset_id = (await call('open_asset', path=str(long_source)))['asset_id']
    for tool, dest, args, dimensions in [
        ('capture_video_frame', deep_output / 'long-source-frame.png', {'subtitles': False}, (96, 160)),
        ('export_video_contact_sheet', frames / 'long-source-sheet.png', {'times': [1], 'columns': 1}, (320, 208)),
    ]:
        capture = await invoke(tool, output=str(dest), **args)
        assert (capture['width'], capture['height']) == dimensions
        assert dest.samefile(capture['output'])
        assert hashlib.sha256(dest.read_bytes()).hexdigest() == capture['output_sha256']
        if tool == 'capture_video_frame':
            red, green, blue = raster(dest, 'scale=1:1')
            assert red > 200 and green + blue < 50, (red, green, blue)


async def run(runtime, clip, out, window=False):
    out.mkdir(parents=True, exist_ok=False)
    fixtures = out / 'fixtures'
    fixtures.mkdir()
    frames = out / 'frames'
    frames.mkdir()
    subtitle = fixtures / '外挂字幕.srt'
    subtitle.write_text('1\n00:00:50,000 --> 00:01:20,000\nFormaView MCP subtitle test\n', 'utf8')
    dual = fixtures / 'dual.mkv'
    chapters = fixtures / 'chapters.txt'
    chapters.write_text(';FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=2031\ntitle=One\n'
                        '[CHAPTER]\nTIMEBASE=1/1000\nSTART=2031\nEND=2032\ntitle=Cue\n'
                        '[CHAPTER]\nTIMEBASE=1/1000\nSTART=2032\nEND=4000\ntitle=Two\n', 'utf8')
    subprocess.run(['ffmpeg','-v','error','-i',str(clip),'-i',str(chapters),'-map_chapters','1','-t','4','-map','0:v:0','-map','0:a:0',
        '-map','0:a:0','-c','copy',str(dual)],check=True)
    scope = out/'scope.json'
    scope.write_text(json.dumps(dict(input_roots=[str(clip.parent),str(fixtures)],
        output_roots=[str(frames)],allow_overwrite=False)), 'utf8')
    env = {k:v for k,v in os.environ.items() if not k.startswith('FORMAVIEW_')}
    env['FORMAVIEW_IMAGE_STATE_ROOT'] = str(out/'journal')
    records = []
    report = dict(runtime=str(runtime),records=records,mode='window' if window else 'background')
    host = None
    try:
        if window:
            host = await asyncio.create_subprocess_exec(str(runtime/'formaview.exe'),'--mcp-scope',str(scope),
                '--trace',str(out/'trace.json'),env=env,stdout=asyncio.subprocess.PIPE)
            while line := await asyncio.wait_for(host.stdout.readline(),30):
                if line.startswith(b'{'):
                    env.update(FORMAVIEW_IMAGE_ENDPOINT=json.loads(line)['endpoint'],FORMAVIEW_DESKTOP='1')
                    break
            else:
                raise RuntimeError('Window endpoint failed to start')
        else:
            env['FORMAVIEW_DESKTOP_SCOPE'] = str(scope)
        params = StdioServerParameters(command=sys.executable,args=[str(runtime/'mcp/image_stdio.py')],env=env)
        async with stdio_client(params) as io, ClientSession(*io) as c:
            report['protocol'] = (await c.initialize()).protocolVersion
            report['tools'] = sorted(t.name for t in (await c.list_tools()).tools)
            asset = None
            async def call(tool, error=None, **args):
                if tool != 'open_asset':
                    args.setdefault('asset_id',asset)
                response = await c.call_tool(tool,args)
                res = response.structuredContent or json.loads(response.content[0].text)
                records.append(dict(tool=tool,args=args,result=res))
                assert not response.isError and res.get('error',{}).get('code') == error,(tool,res)
                return res
            first = await call('open_asset',path=str(clip))
            asset = first['asset_id']
            report['windows'] = window_count(first['host_pid'])
            assert (report['windows'] > 0) == window
            await call('control_video',action='play')
            ls = await call('video_playlist')
            assert Path(ls['items'][ls['current']]['path']).samefile(clip)
            for action in ('next','previous','select'):
                entry = await call('video_playlist',action=action,index=ls['current'])
                assert Path(entry['path']).name == ('02-4K.mp4' if action=='next' else clip.name)
                asset = entry['asset_id']
                assert not entry['paused']
            await call('control_video',action='pause')
            original = await call('get_playback_state')
            for name, field in [('mute','muted'), ('sub-visibility','subtitles_visible'), ('loop-file','repeat_file')]:
                for enabled in [not original[field], original[field]]:
                    changed = await call('set_video_toggle', name=name, enabled=enabled)
                    assert changed[field] == enabled and changed['subtitle_id'] == original['subtitle_id']
                    assert changed['volume'] == original['volume']
            for action, other in [('audio_delay_ms', 'subtitle_delay_ms'), ('subtitle_delay_ms', 'audio_delay_ms')]:
                for delay in (-350, 1250, 0):
                    changed = await call('control_video', action=action, value=delay)
                    assert changed[action] == delay and changed[other] == original[other]
                    assert changed['paused'] and (await call('get_playback_state'))[action] == delay
                for bad in (60001, -60001, .5):
                    await call('control_video', action=action, value=bad, error='invalid_argument')
            await call('control_video', action='seek', value=6)
            for delta, expected in [(4,10),(-6,4)]:
                changed = await call('control_video', action='seek_relative', value=delta)
                assert abs(changed['position'] - expected) < .03
            await call('control_video', action='seek_relative', value=-20, error='invalid_argument')
            for rate in (8, 1):
                assert (await call('control_video',action='speed',value=rate))['speed'] == rate
            listing = await call('video_chapters')
            state = await call('get_playback_state')
            assert state['chapter_count'] == len(listing['chapters']) and state['chapter'] == listing['current']
            if not listing['chapters']:
                assert state['chapter'] == -1 and state['chapter_title'] is None and state['chapter_start'] is None
            await call('video_playlist',action='previous',error='invalid_argument')
            tracks = (await call('list_video_tracks'))['tracks']
            assert (await call('list_video_tracks', query='absent-track-zzz'))['tracks'] == []
            for kind in ('audio','sub'):
                track = next(t for t in tracks if t['type']==kind)
                assert (await call('list_video_tracks', type=kind))['tracks'] == [t for t in tracks if t['type']==kind]
                query = (track['codec'] + ' ' + str(track['id'])).upper()
                found = (await call('list_video_tracks', type=kind, query=query))['tracks']
                assert track in found and all(t['type'] == kind for t in found)
                await call('select_video_track',type=kind,id=0)
                await call('select_video_track',type=kind,id=track['id'])
            await call('select_video_track',type='audio',id=4000,error='invalid_argument')
            await call('load_video_subtitle',path=str(out/'outside.srt'),error='out_of_scope')
            await call('control_video',action='seek',value=60)
            sid = (await call('load_video_subtitle',path=str(subtitle)))['subtitle_id']
            await call('set_video_toggle', name='sub-visibility', enabled=False)
            reloaded = await call('load_video_subtitle',path=str(subtitle))
            assert sid and sid == reloaded['subtitle_id'] and reloaded['subtitles_visible']
            assert sum(t.get('external',False) for t in (await call('list_video_tracks'))['tracks'])==1
            async def shot(name,sub=False):
                dest = frames/(name+'.png')
                await call('capture_video_frame',output=str(dest),subtitles=sub)
                return subprocess.check_output(['ffmpeg','-v','error','-i',str(dest),'-frames:v','1',
                    '-vf','scale=320:144','-pix_fmt','rgb24','-f','rawvideo','-'])
            plain = await shot('original')
            caption = await shot('subtitles',True)
            report['subtitle_changed_pixels'] = sum(plain[i:i+3]!=caption[i:i+3] for i in range(0,len(plain),3))
            assert report['subtitle_changed_pixels'] > 15
            embedded = next(t['id'] for t in tracks if t['type']=='sub')
            await call('set_video_toggle', name='sub-visibility', enabled=False)
            selected = await call('select_video_track',type='sub',id=embedded)
            assert selected['subtitle_id'] == embedded and selected['subtitles_visible']
            assert (await call('select_video_track',type='sub',id=sid))['subtitle_id']==sid
            def chroma(data):
                return sum(max(data[i:i+3])-min(data[i:i+3]) for i in range(0,len(data),3))/(len(data)/3)
            for name,val in [('saturation',-100),('brightness',15),('contrast',20),('sharpen',.8)]:
                filters = (await call('set_video_filter',name=name,value=val))['filters']
                assert abs(filters[name]-val)<1e-6, filters
                # Window-mode filters use mpv's presentation shader; source
                # screenshots exclude that shader. Check decoded pixels in background mode.
                if not window and name=='saturation':
                    grey = await shot('grayscale')
                    report['chroma'] = [chroma(plain),chroma(grey)]
                    assert chroma(grey)<chroma(plain)*.2,report['chroma']
                elif not window:
                    changed = await shot(name)
                    assert changed != plain, name
                await call('set_video_filter',name=name,value=0)
            assert plain==await shot('restored')
            await call('video_ab_loop',action='set',a=61,b=60,error='invalid_argument')
            await call('video_ab_loop',action='set',a=60,b=60.6)
            await call('control_video',action='seek',value=60)
            await call('control_video',action='play')
            positions = []
            for _ in range(23):
                await asyncio.sleep(.09)
                positions.append((await call('get_playback_state'))['position'])
            report['loop_positions'] = positions
            assert sum(a-b>.25 for a,b in zip(positions,positions[1:]))>=2,positions
            await call('video_ab_loop',action='clear')
            await asyncio.sleep(.85)
            assert (await call('control_video',action='pause'))['position']>60.6
            await call('control_video', action='play')
            adjusted = await call('control_video', action='audio_delay_ms', value=150)
            assert not adjusted['paused'] and adjusted['audio_delay_ms'] == 150
            await asyncio.sleep(.25)
            assert (await call('get_playback_state'))['position'] > adjusted['position']
            asset=(await call('open_asset',path=str(dual)))['asset_id']
            assert (await call('control_video',action='pause'))['audio_delay_ms'] == 0
            entries = await call('video_chapters')
            assert [ch['title'] for ch in entries['chapters']] == ['One','Cue','Two']
            for index in (2,0):
                changed = await call('video_chapters',action='select',index=index)
                assert changed['chapter'] == index and abs(changed['position'] - entries['chapters'][index]['time']) < .05
                entry = entries['chapters'][index]
                for state in (changed, await call('get_playback_state')):
                    assert state['chapter_count'] == 3 and state['chapter_title'] == entry['title']
                    assert state['chapter_start'] == entry['time'] and state['paused']
            # A valid chapter may fit entirely between two presented frames.
            cue = await call('video_chapters', action='select', index=1)
            current = max(i for i, ch in enumerate(entries['chapters']) if ch['time'] <= cue['position'])
            assert cue['paused'] and abs(cue['position'] - entries['chapters'][1]['time']) < .05
            assert cue['chapter'] == current and cue['chapter_title'] == entries['chapters'][current]['title']
            await call('video_chapters',action='select',index=3,error='invalid_argument')
            await call('set_video_toggle',name='loop-file',enabled=True)
            await call('control_video',action='seek',value=3.6)
            await call('control_video',action='play')
            for _ in range(30):
                await asyncio.sleep(.05)
                if (await call('get_playback_state'))['position'] < 1:
                    break
            else:
                raise AssertionError('File repeat did not cross EOF')
            await call('control_video',action='pause')
            await call('set_video_toggle',name='loop-file',enabled=False)
            ids=[t['id'] for t in (await call('list_video_tracks'))['tracks'] if t['type']=='audio']
            assert len(ids)==2
            await call('control_video',action='seek',value=.5)
            await call('control_video',action='play')
            for i in reversed(ids):
                changed = await call('select_video_track',type='audio',id=i)
                assert changed['audio_id'] == i and not changed['paused']
                await asyncio.sleep(.15)
                assert (await call('get_playback_state'))['position'] > changed['position']
            await call('control_video',action='pause')
            await verify_contact_sheets(call, fixtures / '三段场景.mp4', frames)
            report['passed']=True
    finally:
        if host and host.returncode is None:
            host.terminate()
            await host.wait()
        (out/'report.json').write_text(json.dumps(report,ensure_ascii=False,indent=2),'utf8')

if __name__=='__main__':
    asyncio.run(run(*(Path(p).resolve() for p in sys.argv[1:4]), window='--window' in sys.argv[4:]))
