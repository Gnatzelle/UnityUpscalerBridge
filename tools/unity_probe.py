"""What a Unity game is built with, as far as UnityUpscalerBridge cares, read from its files (the game need not run).

Usage: python unity_probe.py "<game folder>" [...]
       python unity_probe.py --report "<game folder>" [--find <name> ...]
The second writes <game>_bridge_report.txt to send for a remote diagnosis: the probe below, which engine bindings
UnityPlayer.dll has, the bridge's and OptiScaler's last session (repeats dropped), the game's own Player.log errors,
the settings changed from auto, and with --find the shipped names around <name>. User profile paths are replaced by
%USERPROFILE%.

The first prints Unity version, 32/64-bit, Mono / IL2CPP, render pipeline (HDRP / URP / LWRP / built-in / custom), post-processing
stack, which TAA the bridge can take over, graphics APIs, a few known troublemakers, and a verdict in the bridge's
terms. Class names come from the Managed DLLs (Mono) or global-metadata.dat (IL2CPP): plain strings in both, unless
the metadata is encrypted. Presence only: whether a hook really fires (stripped methods, an inlined call) shows in the
bridge's log, UnityUpscalerBridge.log next to the .asi.
"""
import glob, os, re, struct, sys

VERSION = re.compile(rb'(?:20[12]\d|6000)\.\d+\.\d+[abfp]\d+')

# --- Graphics APIs: BuildSettings.m_GraphicsAPIs in <game>_Data/globalgamemanagers (the -force-* flags it can run with) ---
# An int vector after the Unity version string (tested on 2018.4 to 6000.3); no Unity parsing library needed. D3D12 runs
# with -force-d3d12 even when only D3D11 is listed (same shaders); Vulkan needs its own, so only when it is listed.
API = {2: 'D3D11', 18: 'D3D12', 21: 'Vulkan', 17: 'OpenGL Core'}


def manager_file(arg):
    # A quoted Windows path ending in a backslash ("C:\Games\Foo\") reaches Python with the closing quote kept, since
    # the C runtime reads \" as an escaped quote; PowerShell's tab completion writes paths that way.
    path = os.path.normpath(arg.strip().strip('"\''))
    if os.path.isfile(path):
        if os.path.basename(path).lower() == 'globalgamemanagers':
            return path
        if path.lower().endswith('.exe'):  # <game>.exe sits next to <game>_Data
            return manager_file(os.path.splitext(path)[0] + '_Data')
        return None
    if os.path.isfile(os.path.join(path, 'globalgamemanagers')):  # the _Data folder itself
        return os.path.join(path, 'globalgamemanagers')
    files = glob.glob(os.path.join(glob.escape(path), '*_Data', 'globalgamemanagers'))
    return files[0] if files else None


def int_at(data, off):
    return struct.unpack_from('<i', data, off)[0] if 0 <= off <= len(data) - 4 else -1


def apis_at(data, off):
    n = int_at(data, off)
    if not 1 <= n <= len(API) or off + 4 + 4 * n > len(data):
        return None
    apis = struct.unpack_from(f'<{n}i', data, off + 4)
    return apis if all(a in API for a in apis) and len(set(apis)) == n else None


def graphics_apis(data):
    # BuildSettings ends: m_Version (the full Unity version, length-prefixed; the file header's copy is not),
    # m_AuthToken (hex, absent in some builds), runtimeClassHashes map<int, Hash128> and scriptHashes
    # map<Hash128, Hash128> (2018-2019; later builds move them), then m_GraphicsAPIs.
    lists = []
    for m in re.finditer(rb'(?:20[12]\d|6000)\.\d+\.\d+[a-z]\d+', data):
        if int_at(data, m.start() - 4) != len(m.group()):
            continue
        after_version = (m.end() + 3) & ~3
        starts = [after_version]
        token = int_at(data, after_version)
        if 0 < token <= 256 and re.fullmatch(rb'[0-9a-f]+', data[after_version + 4:after_version + 4 + token]):
            starts.append((after_version + 4 + token + 3) & ~3)
        for off in starts:
            runtime = int_at(data, off)
            scripts = int_at(data, off + 4 + 20 * runtime) if 0 <= runtime < 100000 else -1
            after_maps = off + 4 + 20 * runtime + 4 + 32 * scripts if 0 <= scripts < 100000 else -1
            apis = apis_at(data, off) or apis_at(data, after_maps)
            if apis:
                lists.append(', '.join(API[a] for a in apis))
                break
    return lists


def data_dir(folder):
    found = [d for d in glob.glob(os.path.join(glob.escape(folder), '*_Data')) if os.path.isdir(d)]
    return found[0] if found else None


def bitness(exe):
    try:
        with open(exe, 'rb') as f:
            head = f.read(4096)
        pe = int.from_bytes(head[0x3C:0x40], 'little')
        return {0x8664: '64-bit', 0x14C: '32-bit', 0xAA64: 'ARM64'}.get(int.from_bytes(head[pe + 4:pe + 6], 'little'), '?')
    except OSError:
        return '?'


def unity_version(folder, data):
    # globalgamemanagers starts with it; bundled builds (data.unity3d) have none, UnityPlayer.dll / the exe always do
    for path in [os.path.join(data, 'globalgamemanagers'), os.path.join(folder, 'UnityPlayer.dll')]:
        if os.path.isfile(path):
            with open(path, 'rb') as f:
                m = VERSION.search(f.read(64 << 20))
            if m:
                return m.group().decode()
    return '?'


def corpus(data):
    """All class / namespace / assembly names the game ships, as one bytes blob; and the backend."""
    meta = os.path.join(data, 'il2cpp_data', 'Metadata', 'global-metadata.dat')
    if os.path.isfile(meta):
        with open(meta, 'rb') as f:
            blob = f.read()
        return blob, 'IL2CPP' + ('' if blob[:4] == b'\xaf\x1b\xb1\xfa' else ' (metadata encrypted or packed: names unreadable)')
    managed = os.path.join(data, 'Managed')
    if os.path.isdir(managed):
        parts = []
        for dll in glob.glob(os.path.join(managed, '*.dll')):
            parts.append(os.path.basename(dll).encode())
            with open(dll, 'rb') as f:
                parts.append(f.read())
        # Unity's legacy ".NET 3.5" runtime: <game>_Data/Mono/EmbedRuntime/mono.dll, not MonoBleedingEdge's mono-2.0-bdwgc
        legacy = os.path.isfile(os.path.join(data, 'Mono', 'EmbedRuntime', 'mono.dll'))
        return b'\n'.join(parts), 'Mono (legacy .NET 3.5 runtime)' if legacy else 'Mono'
    return b'', '?'


def has(blob, *names):
    return all(n.encode() in blob for n in names)


def urp_major(version):
    # URP / SRP Core ship per Unity release; a backport (Solo Leveling: URP 12 with 14's TAA) shows through its classes
    m = re.match(r'(\d+)\.(\d+)', version)
    if not m:
        return None
    y, r = int(m.group(1)), int(m.group(2))
    table = {(2019, 3): 7, (2019, 4): 7, (2020, 1): 8, (2020, 2): 10, (2020, 3): 10, (2021, 1): 11, (2021, 2): 12,
             (2021, 3): 12, (2022, 1): 13, (2022, 2): 14, (2022, 3): 14, (2023, 1): 15, (2023, 2): 16}
    return 17 if y >= 6000 else table.get((y, r))


def probe(folder):
    folder = os.path.normpath(folder.strip().strip('"\''))
    name = os.path.basename(folder)
    data = data_dir(folder)
    if not data:
        return f'{name}: no *_Data folder (not a Unity game?)'
    exe = os.path.join(folder, os.path.basename(data)[:-5] + '.exe')
    if not os.path.isfile(exe) and not os.path.isfile(os.path.join(folder, 'UnityPlayer.dll')):
        return f'{name}: no {os.path.basename(exe)} or UnityPlayer.dll (uninstalled, only leftovers?)'
    version = unity_version(folder, data)
    blob, backend = corpus(data)
    out = [f'{name}', f'  Unity {version}, {bitness(exe)}, {backend}']

    # By assembly (a Managed DLL's file name, an image name in the metadata): namespaces show up in other pipelines'
    # DLLs too (Core's InternalsVisibleTo names every pipeline), the .dll suffix only on the assembly itself. Shipped is not used, but a game rarely ships two.
    hdrp = has(blob, 'Unity.RenderPipelines.HighDefinition.Runtime.dll')
    lwrp = has(blob, 'Unity.RenderPipelines.Lightweight.Runtime.dll')
    urp = has(blob, 'Unity.RenderPipelines.Universal.Runtime.dll')
    urp_taa = urp and has(blob, 'TemporalAA', 'TemporalAAQuality')
    stp = urp and has(blob, 'StpUtils')
    ppv2 = has(blob, 'UnityEngine.Rendering.PostProcessing') and has(blob, 'TemporalAntialiasing')
    ppv1 = has(blob, 'UnityEngine.PostProcessing') and has(blob, 'TaaComponent')
    ppv1_old = ppv1 and not has(blob, '<jitterVector>k__BackingField')

    if hdrp:
        pipeline = 'HDRP' + (', DLSS pass in the build' if has(blob, 'DLSSPass') else '')
    elif urp:
        major = urp_major(version)
        pipeline = f'URP {major or "?"}' + (', TAA' if urp_taa else ', no TAA') + (', STP' if stp else '')
        if urp_taa and major and major < 14:
            pipeline += f' (TAA backported into URP {major})'
        if has(blob, 'Renderer2DData'):
            pipeline += ', 2D renderer in the build'
    elif lwrp:
        pipeline = 'LWRP'
    else:
        pipeline = 'built-in (or a custom SRP: see the notes)'
    post = ', '.join(p for p, on in [('PPv1' + (' (old, no jitterVector)' if ppv1_old else ''), ppv1), ('PPv2', ppv2)] if on) or 'none'
    out.append(f'  pipeline: {pipeline}; post-processing stack: {post}')

    path = manager_file(data)
    lists = []
    if path:
        with open(path, 'rb') as f:
            lists = graphics_apis(f.read())
        out.append(f'  graphics APIs: {lists[0] if len(lists) == 1 else lists or "not found"}')
    else:
        out.append('  graphics APIs: unknown (no globalgamemanagers; bundled build)')

    notes = []
    for cls, why in [('BeautifyEffect', 'Beautify: if the game grades the screen after the UI with it, Hudless comes out washed out (Blue Prince; The Planet Crafter is fine)'),
                     ('NeoPostProcessPass', "Netmarble's post-processing pass (Solo Leveling)"),
                     ('SRP_TAA', 'a custom SRP with its own TAA (Moon Studios)')]:
        if has(blob, cls):
            notes.append(why)
    boot = os.path.join(data, 'boot.config')
    if os.path.isfile(boot) and re.search(r'^nolog=', open(boot, encoding='utf-8', errors='ignore').read(), re.M):
        notes.append('boot.config has nolog=: Unity writes no Player.log (remove the line to get one)')
    for n in notes:
        out.append(f'  note: {n}')

    # The verdict, in the bridge's own summary terms
    if bitness(exe) == '32-bit':
        verdict = 'not compatible: 32-bit game (OptiScaler and the bridge are 64-bit)'
    elif len(lists) == 1 and not any(a in lists[0] for a in ('D3D11', 'D3D12', 'Vulkan')):
        # -force-d3d11 / -force-d3d12 only pick among the APIs the shaders were built for (The Last Campfire)
        verdict = f'not compatible: built for {lists[0]} only, which OptiScaler does not hook (D3D11 / D3D12 / Vulkan)'
    elif 'legacy' in backend:
        verdict = ("not compatible yet: Unity's legacy Mono runtime (mono.dll); the bridge needs IL2CPP or "
                   "MonoBleedingEdge's mono-2.0-bdwgc.dll")
    elif backend.startswith('IL2CPP (metadata'):
        verdict = 'unknown: class names unreadable, run it and read the bridge log'
    elif hdrp:
        verdict = 'likely: HDRP DLSS / TAA'
    elif lwrp:
        verdict = 'not compatible: LWRP has no TAA, jitter or motion vectors'
    elif urp and not urp_taa:
        verdict = ("likely: the bridge's own TAA for URP 10-13 via Force TAA (main camera with post-processing on, "
                   'D3D11 / D3D12; moving objects get camera motion only, their own with ObjectMotion on URP 12-13)')
    elif urp:
        verdict = 'likely: URP TAA (turn it on in the game, or Force TAA)'
    elif ppv1_old:
        verdict = 'not compatible: old PPv1 TAA layout (as SIGNALIS)'
    elif ppv1 or ppv2:
        verdict = f'likely: {"PPv2" if ppv2 else "PPv1"} TAA (turn it on in the game, or Force TAA)'
    elif has(blob, 'SadCatStudios.Rendering', 'TaaPass'):
        verdict = "likely: Sad Cat Studios' own pipeline (REPLACED), its TAA as DLAA"
    else:
        verdict = 'maybe: built-in Force TAA, if the build kept the Camera / CommandBuffer methods it needs (see the log)'
    out.append(f'  verdict: {verdict}')
    return '\n'.join(out)


# --- Report mode: everything a remote diagnosis needs, in one text file ---

# Engine bindings the bridge resolves when IL2CPP stripped the C# wrapper; every name starting with one is listed, so a
# renamed variant shows (Unity 6's ..._Injected: Blue Prince).
BINDINGS = ['UnityEngine.Rendering.CommandBuffer::IssuePluginEvent', 'UnityEngine.Texture::GetNativeTexturePtr',
            'UnityEngine.GL::GLIssuePluginEvent', 'UnityEngine.Rendering.CommandBuffer::Blit',
            'UnityEngine.Rendering.CommandBuffer::CopyTexture', 'UnityEngine.Rendering.CommandBuffer::SetRenderTarget',
            'PlayerLoop::GetCurrentPlayerLoopInternal', 'PlayerLoop::SetPlayerLoopInternal',
            'UnityEngine.Shader::GetGlobalTexture', 'UnityEngine.Shader::PropertyToID', 'UnityEngine.Shader::Find',
            'UnityEngine.Display::GetRenderingBuffers', 'UnityEngine.Camera::get_main',
            # built-in Force TAA's jitter: stripped C# wrappers here stop it (Disco Elysium)
            'UnityEngine.Camera::get_projectionMatrix', 'UnityEngine.Camera::set_projectionMatrix',
            'UnityEngine.Camera::set_nonJitteredProjectionMatrix', 'UnityEngine.Camera::ResetProjectionMatrix',
            'UnityEngine.Camera::get_worldToCameraMatrix', 'UnityEngine.Camera::set_depthTextureMode',
            'UnityEngine.SystemInfo::GetGraphicsDeviceType', 'UnityEngine.Time::get_frameCount']
HOME = os.path.expanduser('~')


def private(text):
    """User profile paths out of everything the report quotes."""
    return text.replace(HOME, '%USERPROFILE%').replace(HOME.replace('\\', '/'), '%USERPROFILE%')


def bindings(folder):
    player = os.path.join(folder, 'UnityPlayer.dll')
    if not os.path.isfile(player):
        return ['  (no UnityPlayer.dll)']
    with open(player, 'rb') as f:
        names = set(m.group().decode() for m in re.finditer(rb'UnityEngine\.[A-Za-z0-9_.]+::[A-Za-z0-9_]+', f.read()))
    out = []
    for base in BINDINGS:
        found = sorted(n for n in names if base in n and n[n.index(base):].startswith(base))
        out.append(f'  {base}: {", ".join(n.split("::")[1] for n in found) if found else "MISSING"}')
    return out


def find_names(data, blob, word):
    """Every distinct shipped name containing `word` (classes, methods, fields, shader names); on Mono, which DLLs."""
    ident = re.compile(rb'[A-Za-z0-9_<>.`/ ]*' + re.escape(word.encode()) + rb'[A-Za-z0-9_<>.`/]*')
    found = set(m.group().strip().decode('ascii', 'replace') for m in ident.finditer(blob))
    names = sorted(n for n in found if n[1:] not in found)  # a length-prefixed copy reads one byte early ("3UnityEngine...")
    if not names:
        return [f'  {word}: not found']
    out = [f'  {len(names)} names: ' + ', '.join(names[:80]) + (' ...' if len(names) > 80 else '')]
    managed = os.path.join(data, 'Managed')
    if os.path.isdir(managed):
        dlls = [os.path.basename(d) for d in glob.glob(os.path.join(managed, '*.dll')) if word.encode() in open(d, 'rb').read()]
        out.append(f'  in {", ".join(dlls)}')
    return out


def last_session(path, marker, keep, numbers=True):
    """The last session of a log (from the last line containing `marker`), repeats dropped; `keep(line)` filters.
    `numbers` False: lines differing only in numbers / addresses count as repeats."""
    lines = open(path, encoding='utf-8', errors='replace').read().splitlines()
    start = max((i for i, l in enumerate(lines) if marker in l), default=0)
    seen, out = set(), []
    for line in lines[start:]:
        body = re.sub(r'^\[[\d:.]+\]\s*(\[\w\]\s*)?', '', line)  # timestamp (and level) off for the repeat check
        if not numbers:
            body = re.sub(r'0x[0-9a-fA-F]+|[0-9a-fA-F]{8,}|\d+', '#', body)
        if keep(line) and body not in seen:
            seen.add(body)
            out.append(line)
    return out


def bridge_log(folder):
    logs = sorted(glob.glob(os.path.join(glob.escape(folder), '**', 'UnityUpscalerBridge*.log'), recursive=True),
                  key=os.path.getmtime)
    if not logs:
        return ['  (no UnityUpscalerBridge.log under the game folder)']
    samples = {'n': 0}

    def keep(line):  # a few NGX evaluations show jitter / mv scale / reset; thousands add nothing
        if 'evaluate ok' not in line:
            return True
        samples['n'] += 1
        return samples['n'] <= 4
    lines = last_session(logs[-1], 'loaded, OptiScaler plugin API', keep)
    return [f'  {private(logs[-1])}, last session:'] + ['  ' + l for l in lines[:400]]


def unity_log(data):
    """The game's Player.log (LocalLow\\<company>\\<product>, from app.info): its header and every distinct error."""
    info = os.path.join(data, 'app.info')
    if not os.path.isfile(info):
        return ['  (no app.info: Player.log location unknown)']
    company, product = (open(info, encoding='utf-8', errors='replace').read().splitlines() + ['', ''])[:2]
    base = os.path.join(HOME, 'AppData', 'LocalLow', company, product)
    out = []
    boot = os.path.join(data, 'boot.config')
    if os.path.isfile(boot) and re.search(r'^nolog=', open(boot, encoding='utf-8', errors='ignore').read(), re.M):
        out.append('  boot.config has nolog=: no Player.log is written (remove the line, run again)')
    for name in ['Player.log', 'Player-prev.log']:
        path = os.path.join(base, name)
        if not os.path.isfile(path):
            out.append(f'  {private(path)}: not found')
            continue
        lines = open(path, encoding='utf-8', errors='replace').read().splitlines()
        out.append(f'  {private(path)} ({len(lines)} lines):')
        # Engine version, GPU, graphics API: up to where the engine hands over to the game's scripts, whose own lines
        # can carry account names (Skul logged the Steam user name)
        header = []
        for l in lines[:25]:
            if l.startswith('Begin MonoManager') or l.startswith('<RI>') or 'UnloadTime' in l:
                break
            header.append(l)
        out += ['    ' + l for l in header]
        counts, firsts, i = {}, [], 0
        while i < len(lines):
            if not re.search(r'Exception|Error|error CS|not supported|Failed|Crash', lines[i]):
                i += 1
                continue
            size = 8 if 'Exception' in lines[i] else 1  # with its stack trace, whose lines name Exception too
            block = '\n'.join(lines[i:i + size])
            if block not in counts:
                firsts.append(block)
            counts[block] = counts.get(block, 0) + 1
            i += size
        for block in firsts[:40]:
            out.append(f'    [{counts[block]}x] ' + block.replace('\n', '\n          '))
        if len(firsts) > 40:
            out.append(f'    ... {len(firsts) - 40} more distinct errors')
    return out


def optiscaler(folder):
    out = []
    log = os.path.join(folder, 'OptiScaler.log')
    if os.path.isfile(log):
        # Warnings, errors, and info lines about the GPU / upscaler; debug and trace lines are noise here
        important = re.compile(r'\[[WE]\]|\[I\].*(Creating new .* feature|Upscaler|GPU|Adapter|Game Version)')
        lines = last_session(log, 'OptiScaler v', lambda l: bool(important.search(l)) and 'UnityUpscalerBridge' not in l,
                             numbers=False)
        out.append(f'  OptiScaler.log, last session ({len(lines)} distinct lines kept):')
        out += ['    ' + l[:220] for l in lines[:120]]
    else:
        out.append('  (no OptiScaler.log in the game folder)')
    for ini in glob.glob(os.path.join(glob.escape(folder), '**', '*.ini'), recursive=True):
        if os.path.basename(ini).lower() not in ('optiscaler.ini', 'unityupscalerbridge.ini'):
            continue
        section, changed = '', []
        for l in open(ini, encoding='utf-8', errors='replace').read().splitlines():
            l = l.strip()
            if l.startswith('['):
                section = l
            elif '=' in l and not l.startswith(';') and l.split('=', 1)[1].strip().lower() not in ('auto', ''):
                changed.append(f'    {section} {l}')
        out.append(f'  {private(ini)}: {len(changed)} settings not auto')
        out += changed[:80]
    return out


def report(folder, finds):
    folder = os.path.normpath(folder.strip().strip('"\''))
    data = data_dir(folder)
    parts = ['== Probe', probe(folder)]
    if data:
        parts += ['', '== Engine bindings (UnityPlayer.dll)'] + bindings(folder)
        if finds:
            blob, _ = corpus(data)
            for word in finds:
                parts += ['', f'== Names with "{word}"'] + find_names(data, blob, word)
        parts += ['', '== Bridge log'] + bridge_log(folder)
        parts += ['', '== Unity Player.log'] + unity_log(data)
    parts += ['', '== OptiScaler'] + optiscaler(folder)
    name = re.sub(r'[^\w.-]+', '_', os.path.basename(folder))
    path = os.path.abspath(f'{name}_bridge_report.txt')
    with open(path, 'w', encoding='utf-8') as f:
        f.write(private('\n'.join(parts)) + '\n')
    return path


if __name__ == '__main__':
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__.strip())
    finds = [args[i + 1] for i, a in enumerate(args) if a == '--find' and i + 1 < len(args)]
    folders = [a for i, a in enumerate(args) if a not in ('--report', '--find') and (i == 0 or args[i - 1] != '--find')]
    for folder in folders:
        if '--report' in args:
            print(f'report written: {report(folder, finds)}')
        else:
            print(probe(folder))
