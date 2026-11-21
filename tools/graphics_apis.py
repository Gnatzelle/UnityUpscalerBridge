"""Print the graphics APIs a Unity game was built with (the -force-* flags it can run with).

Usage: python graphics_apis.py "<game folder>" [...]
Each argument can be the game folder, its <game>_Data folder, the game's .exe or globalgamemanagers itself.

Reads BuildSettings.m_GraphicsAPIs from <game>_Data/globalgamemanagers: an int vector that follows the script hash
strings. No Unity parsing library needed. D3D12 runs with -force-d3d12 even when only D3D11 is listed (same shaders);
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


def graphics_apis(data):
    lists = []
    for off in range(8, len(data) - 16, 4):
        n = struct.unpack_from('<i', data, off)[0]
        if 1 <= n <= 4 and re.fullmatch(rb'[0-9a-f]{8}', data[off - 8:off]):
            apis = struct.unpack_from(f'<{n}i', data, off + 4)
            if all(a in API for a in apis) and len(set(apis)) == n:
                lists.append(', '.join(API[a] for a in apis))
    return lists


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
