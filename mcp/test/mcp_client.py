#!/usr/bin/env python3
"""End-to-end test for the ares-mcp multi-system MCP server.

Spawns `ares-mcp mcp`, speaks newline-delimited JSON-RPC 2.0 over stdio, and
drives the full workflow across Nintendo 64 (n64), Sega Mega Drive (md), and
Neo Geo Pocket Color (ngpc):

    initialize -> notifications/initialized -> tools/list
    -> ares_load -> ares_run -> ares_screenshot -> ares_input -> ares_log
    -> ares_status (plus legacy n64_* alias check)
    -> error paths (unknown tool, unknown method, pause while stopped)

By default (--system all), it generates clean-room test ROMs in a temporary
directory for all three systems and verifies rendered pixels, dimensions,
controller input round-trips, and clean shutdown.

Usage:
    mcp_client.py [--system {all,n64,md,ngpc}] [--rom PATH] [--bios PATH]
                  [--bin PATH] [--no-check] [--frames N]
"""

import argparse
import base64
import json
import os
import struct
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


# --- nall's PNG is simple: 8-bit, RGB (type 2) or RGBA (type 6), filter 0,
# --- IDAT is a sequence of stored (uncompressed) deflate blocks.

def decode_png(data):
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not a PNG')
    pos, idat, width, height, colortype = 8, b'', 0, 0, 0
    while pos + 8 <= len(data):
        (length,) = struct.unpack('>I', data[pos:pos + 4])
        ctype = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        if ctype == b'IHDR':
            width, height, _depth, colortype = struct.unpack('>IIBB', chunk[:10])
        elif ctype == b'IDAT':
            idat += chunk
        elif ctype == b'IEND':
            break
        pos += 12 + length
    if colortype not in (2, 6):
        raise ValueError(f'unsupported color type {colortype}')
    bpp = 3 if colortype == 2 else 4

    # stored-block inflate
    if idat[:2] != b'\x78\xda':
        raise ValueError('unexpected zlib header')
    raw, i = b'', 2
    while i < len(idat):
        btype = idat[i]; i += 1
        ln = idat[i] | (idat[i + 1] << 8); i += 2
        nln = idat[i] | (idat[i + 1] << 8); i += 2
        if nln != (~ln & 0xFFFF):
            raise ValueError('bad stored block length')
        raw += idat[i:i + ln]; i += ln
        if btype == 1:
            break

    stride = width * bpp
    rows = []
    for y in range(height):
        off = y * (stride + 1)
        ftype = raw[off]
        if ftype != 0:
            raise ValueError(f'nall should write filter 0, got {ftype}')
        rows.append(bytes(raw[off + 1:off + 1 + stride]))
    return width, height, rows, bpp


def pixel(rows, bpp, x, y):
    off = x * bpp
    return rows[y][off:off + 3]


# --- protocol client ----------------------------------------------------------

class Client:
    def __init__(self, proc):
        self.proc = proc
        self.next_id = 0

    def request(self, method, params=None):
        self.next_id += 1
        msg = {'jsonrpc': '2.0', 'id': self.next_id, 'method': method}
        if params is not None:
            msg['params'] = params
        self.proc.stdin.write(json.dumps(msg).encode() + b'\n')
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        if not line:
            raise RuntimeError('server closed stdout (no response)')
        return json.loads(line)

    def notify(self, method, params=None):
        msg = {'jsonrpc': '2.0', 'method': method}
        if params is not None:
            msg['params'] = params
        self.proc.stdin.write(json.dumps(msg).encode() + b'\n')
        self.proc.stdin.flush()

    def call(self, name, arguments=None):
        r = self.request('tools/call', {'name': name, 'arguments': arguments or {}})
        if 'error' in r:
            raise RuntimeError(f'{name}: JSON-RPC error {r["error"]}')
        result = r['result']
        if result.get('isError'):
            text = next((i['text'] for i in result['content'] if i['type'] == 'text'), '?')
            raise RuntimeError(f'{name}: tool error: {text}')
        return result

    def text_of(self, result):
        return next((i['text'] for i in result['content'] if i['type'] == 'text'), '')


def expect(cond, what):
    if not cond:
        print(f'FAIL: {what}')
        sys.exit(1)
    print(f'  ok: {what}')


def run_generator(script_name, *args):
    script = os.path.join(REPO, 'mcp', 'test', script_name)
    res = subprocess.run([sys.executable, script, *args], capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f'{script_name} failed: {res.stderr or res.stdout}')


def check_not_black(rows, width, height, bpp, label):
    nonblack = 0
    for y in range(0, height, 4):
        for x in range(0, width, 4):
            r_, g_, b_ = pixel(rows, bpp, x, y)
            if r_ >= 0x10 or g_ >= 0x10 or b_ >= 0x10:
                nonblack += 1
    expect(nonblack > 0, f'{label}: frame is not fully black')


def take_screenshot(client, shot_path, label):
    result = client.call('ares_screenshot', {'path': shot_path})
    image = next((i for i in result['content'] if i['type'] == 'image'), None)
    expect(image is not None, f'{label}: screenshot returned an image content item')
    expect(image['mimeType'] == 'image/png', f'{label}: mimeType is image/png')
    png = base64.b64decode(image['data'])
    expect(os.path.isfile(shot_path) and open(shot_path, 'rb').read() == png,
           f'{label}: inline PNG matches saved file')
    width, height, rows, bpp = decode_png(png)
    print(f'  [{label}] frame: {width}x{height} ({bpp} bytes/pixel)')
    check_not_black(rows, width, height, bpp, label)
    return width, height, rows, bpp


def test_n64(client, rom, scratch, frames, no_check):
    print('\n--- Testing N64 ---')
    result = client.call('ares_load', {'rom': rom, 'save_dir': scratch})
    print(f'  load: {client.text_of(result)}')

    result = client.call('ares_run', {'frames': frames})
    text = client.text_of(result)
    print(f'  run:  {text}')
    expect(f'Ran {frames} frames' in text, 'n64: run reported requested frame count')

    width, height, rows, bpp = take_screenshot(client, os.path.join(scratch, 'n64.png'), 'n64')

    if not no_check:
        green = white = black = sampled = 0
        for y in range(0, height, 2):
            for x in range(0, width, 2):
                sampled += 1
                r_, g_, b_ = pixel(rows, bpp, x, y)
                if r_ < 0x40 and g_ > 0xC0 and b_ < 0x40:
                    green += 1
                elif r_ > 0xF0 and g_ > 0xF0 and b_ > 0xF0:
                    white += 1
                elif r_ < 0x10 and g_ < 0x10 and b_ < 0x10:
                    black += 1
        expect(black != sampled, 'n64: frame is not all black')
        expect(green > sampled * 0.10, f'n64: green band rendered (green={green}/{sampled})')
        expect(white > sampled * 0.03, f'n64: white box rendered (white={white}/{sampled})')

    result = client.call('ares_input', {'control': 'start', 'action': 'tap'})
    expect('ok' in client.text_of(result).lower(), 'n64: ares_input start tap accepted')
    client.call('ares_input', {'control': 'a', 'action': 'press'})
    client.call('ares_input', {'control': 'a', 'action': 'release'})
    client.call('ares_input', {'control': 'y', 'action': 'press', 'value': 80})
    client.call('ares_input', {'control': 'y', 'action': 'release'})
    try:
        client.call('ares_input', {'control': 'nope', 'action': 'tap'})
        expect(False, 'n64: unknown control should be a tool error')
    except RuntimeError as e:
        expect('unknown control' in str(e), 'n64: rejects unknown control')

    result = client.call('ares_log', {'limit': 50})
    logtext = client.text_of(result)
    expect(logtext.strip() != '(log is empty)', 'n64: log is not empty')
    expect('loaded' in logtext.lower(), 'n64: log mentions ROM load')
    expect(client.call('ares_log', {'limit': 10, 'filter': 'ZQX_NOT_THERE'})['content'][0]['text'] == '(log is empty)',
           'n64: log filter returns empty for non-matching filter')

    status = json.loads(client.text_of(client.call('ares_status')))
    expect(status['loaded'] is True, 'n64: status.loaded')
    expect(status['system'] == 'n64', 'n64: status.system == n64')
    expect(status['frames'] >= frames, 'n64: status.frames >= requested')
    expect(status['running'] is False, 'n64: core stopped after ares_run')

    legacy_status = json.loads(client.text_of(client.call('n64_status')))
    expect(legacy_status['system'] == 'n64', 'n64: legacy n64_status alias works')


def test_md(client, rom, scratch, frames, no_check):
    print('\n--- Testing Sega Mega Drive ---')
    result = client.call('ares_load', {'rom': rom, 'save_dir': scratch})
    print(f'  load: {client.text_of(result)}')

    result = client.call('ares_run', {'frames': frames})
    text = client.text_of(result)
    print(f'  run:  {text}')
    expect(f'Ran {frames} frames' in text, 'md: run reported requested frame count')

    width, height, rows, bpp = take_screenshot(client, os.path.join(scratch, 'md.png'), 'md')

    if not no_check:
        green = sampled = 0
        for y in range(0, height, 4):
            for x in range(0, width, 4):
                sampled += 1
                r_, g_, b_ = pixel(rows, bpp, x, y)
                if r_ < 0x40 and g_ > 0xC0 and b_ < 0x40:
                    green += 1
        expect(green > sampled * 0.50, f'md: green backdrop rendered (green={green}/{sampled})')

    for ctrl in ('start', 'a', 'c', 'x', 'mode'):
        result = client.call('ares_input', {'control': ctrl, 'action': 'tap'})
        expect('ok' in client.text_of(result).lower(), f'md: ares_input {ctrl} tap accepted')
    try:
        client.call('ares_input', {'control': 'nope', 'action': 'tap'})
        expect(False, 'md: unknown control should be a tool error')
    except RuntimeError as e:
        expect('unknown control' in str(e), 'md: rejects unknown control')

    status = json.loads(client.text_of(client.call('ares_status')))
    expect(status['loaded'] is True, 'md: status.loaded')
    expect(status['system'] == 'md', 'md: status.system == md')
    expect(status['frames'] >= frames, 'md: status.frames >= requested')
    expect(status['running'] is False, 'md: core stopped after ares_run')


def test_ngpc(client, rom, bios, scratch, frames, no_check):
    print('\n--- Testing Neo Geo Pocket Color ---')
    result = client.call('ares_load', {'rom': rom, 'bios': bios, 'save_dir': scratch})
    print(f'  load: {client.text_of(result)}')

    result = client.call('ares_run', {'frames': frames})
    text = client.text_of(result)
    print(f'  run:  {text}')
    expect(f'Ran {frames} frames' in text, 'ngpc: run reported requested frame count')

    width, height, rows, bpp = take_screenshot(client, os.path.join(scratch, 'ngpc.png'), 'ngpc')
    expect(width == 160 and height == 152, f'ngpc: frame dimensions 160x152 (got {width}x{height})')

    if not no_check:
        green = sampled = 0
        for y in range(0, height, 4):
            for x in range(0, width, 4):
                sampled += 1
                r_, g_, b_ = pixel(rows, bpp, x, y)
                if r_ < 0x40 and g_ > 0xC0 and b_ < 0x40:
                    green += 1
        expect(green > sampled * 0.50, f'ngpc: green background rendered (green={green}/{sampled})')

    for ctrl in ('a', 'b', 'option', 'up'):
        result = client.call('ares_input', {'control': ctrl, 'action': 'tap'})
        expect('ok' in client.text_of(result).lower(), f'ngpc: ares_input {ctrl} tap accepted')
    try:
        client.call('ares_input', {'control': 'nope', 'action': 'tap'})
        expect(False, 'ngpc: unknown control should be a tool error')
    except RuntimeError as e:
        expect('unknown control' in str(e), 'ngpc: rejects unknown control')

    status = json.loads(client.text_of(client.call('ares_status')))
    expect(status['loaded'] is True, 'ngpc: status.loaded')
    expect(status['system'] == 'ngpc', 'ngpc: status.system == ngpc')
    expect(status['frames'] >= frames, 'ngpc: status.frames >= requested')
    expect(status['running'] is False, 'ngpc: core stopped after ares_run')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--system', choices=('all', 'n64', 'md', 'ngpc'), default='all')
    ap.add_argument('--rom', help='ROM path (used when --system is a single core)')
    ap.add_argument('--bios', help='NGPC BIOS path (optional for --system all; synthetic BIOS generated)')
    ap.add_argument('--bin', default=os.path.join(REPO, 'build', 'rundir', 'bin', 'ares-mcp'))
    ap.add_argument('--frames', type=int, default=60)
    ap.add_argument('--no-check', action='store_true', help='skip pixel-content checks (arbitrary ROMs)')
    args = ap.parse_args()

    scratch = tempfile.mkdtemp(prefix='ares-mcp-e2e-')
    print(f'binary:   {args.bin}')
    print(f'scratch:  {scratch}')

    stderr_file = open(os.path.join(scratch, 'server-stderr.log'), 'w')
    proc = subprocess.Popen(
        [args.bin, 'mcp'],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=stderr_file,
        cwd=scratch,
    )
    client = Client(proc)

    # 1) initialize
    r = client.request('initialize', {
        'protocolVersion': '2025-03-26',
        'capabilities': {},
        'clientInfo': {'name': 'ares-mcp-e2e', 'version': '1.0'},
    })
    expect('result' in r, 'initialize returned a result')
    expect(r['result']['serverInfo']['name'] == 'ares-mcp', 'serverInfo.name == ares-mcp')
    expect(r['result']['protocolVersion'] in ('2024-11-05', '2025-03-26', '2025-06-18'),
           f"protocolVersion {r['result']['protocolVersion']}")
    client.notify('notifications/initialized')

    # 2) tools/list
    r = client.request('tools/list')
    tools = {t['name']: t for t in r['result']['tools']}
    expected = {'ares_status', 'ares_load', 'ares_run', 'ares_input', 'ares_screenshot',
                'ares_log', 'ares_record', 'ares_pause', 'ares_resume', 'ares_stop'}
    expect(expected <= set(tools), f'tools/list has all {len(expected)} tools')
    expect(all('inputSchema' in t and t['inputSchema'].get('type') == 'object' for t in tools.values()),
           'every tool has an object inputSchema')

    status = json.loads(client.text_of(client.call('ares_status')))
    expect(set(status.get('supported_systems', [])) == {'n64', 'md', 'ngpc'},
           'status advertises supported_systems n64, md, ngpc')

    # 3) per-system tests
    if args.system in ('all', 'n64'):
        if args.rom and args.system == 'n64':
            n64_rom = os.path.abspath(args.rom)
        else:
            n64_rom = os.path.join(scratch, 'green.z64')
            run_generator('make_green_rom.py', os.path.join(REPO, 'mcp', 'test', 'ipl3_seed.bin'), n64_rom)
        n64_frames = args.frames if args.system == 'n64' else max(args.frames, 120)
        test_n64(client, n64_rom, scratch, n64_frames, args.no_check)

    if args.system in ('all', 'md'):
        if args.rom and args.system == 'md':
            md_rom = os.path.abspath(args.rom)
        else:
            md_rom = os.path.join(scratch, 'test.md')
            run_generator('make_md_test_rom.py', md_rom)
        test_md(client, md_rom, scratch, args.frames, args.no_check)

    if args.system in ('all', 'ngpc'):
        if args.rom and args.system == 'ngpc':
            ngpc_rom = os.path.abspath(args.rom)
            ngpc_bios = os.path.abspath(args.bios) if args.bios else None
            if not ngpc_bios:
                raise RuntimeError('--bios is required with --system ngpc --rom')
        else:
            ngpc_bios = os.path.join(scratch, 'ngpc-bios.rom')
            ngpc_rom = os.path.join(scratch, 'test.ngpc')
            run_generator('make_ngpc_test_rom.py', ngpc_bios, ngpc_rom)
        test_ngpc(client, ngpc_rom, ngpc_bios, scratch, args.frames, args.no_check)

    # 4) pause on stopped core is a graceful error
    try:
        client.call('ares_pause')
        expect(False, 'ares_pause should fail while stopped')
    except RuntimeError as e:
        expect('not running' in str(e), 'ares_pause on stopped core reports a tool error')

    # 5) error paths
    r = client.request('tools/call', {'name': 'no_such_tool', 'arguments': {}})
    expect(r.get('error', {}).get('code') == -32602, 'unknown tool -> -32602')
    r = client.request('bogus/method', {})
    expect(r.get('error', {}).get('code') == -32601, 'unknown method -> -32601')

    # 6) clean shutdown on EOF
    proc.stdin.close()
    proc.wait(timeout=60)
    expect(proc.returncode == 0, f'server exited cleanly (rc={proc.returncode})')

    print('\nALL OK — MCP end-to-end test passed')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Exception as e:
        print(f'\nFAIL: {e}')
        for f in sorted(os.listdir(tempfile.gettempdir()), reverse=True):
            if f.startswith('ares-mcp-e2e-'):
                log = os.path.join(tempfile.gettempdir(), f, 'server-stderr.log')
                if os.path.isfile(log):
                    lines = open(log).readlines()[-15:]
                    if lines:
                        print('--- server stderr (tail) ---')
                        print(''.join(lines), end='')
                    break
        sys.exit(1)
