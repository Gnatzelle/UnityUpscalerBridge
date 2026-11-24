"""Print the graphics APIs a Unity game was built with (the -force-* flags it can run with).

Usage: python graphics_apis.py "<game folder>" [...]
Each argument can be the game folder, its <game>_Data folder, the game's .exe or globalgamemanagers itself.

Reads BuildSettings.m_GraphicsAPIs from <game>_Data/globalgamemanagers: an int vector after the Unity version string
(tested on 2018.4 to 6000.3). No Unity parsing library needed. D3D12 runs with -force-d3d12 even when only D3D11 is listed (same shaders);
Vulkan needs its own shaders, so -force-vulkan works only when Vulkan is listed.
"""
import glob, os, re, struct, sys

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


if __name__ == '__main__':  # unity_probe.py imports the functions above
    if len(sys.argv) < 2:
        sys.exit(__doc__.strip())
    for arg in sys.argv[1:]:
        name = os.path.basename(os.path.normpath(arg.strip().strip('"\'')))
        path = manager_file(arg)
        if not path:
            print(f'{name}: no *_Data/globalgamemanagers (not a Unity game?)')
            continue
        with open(path, 'rb') as f:
            lists = graphics_apis(f.read())
        print(f'{name}: {lists[0] if len(lists) == 1 else lists or "not found"}')
