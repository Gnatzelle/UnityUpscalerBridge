"""Print the graphics APIs a Unity game was built with (the -force-* flags it can run with).

Usage: python graphics_apis.py "<game folder>" [...]

Reads BuildSettings.m_GraphicsAPIs from <game>_Data/globalgamemanagers: an int vector that follows the script hash
strings. No Unity parsing library needed. D3D12 runs with -force-d3d12 even when only D3D11 is listed (same shaders);
Vulkan needs its own shaders, so -force-vulkan works only when Vulkan is listed.
"""
import glob, os, re, struct, sys

API = {2: 'D3D11', 18: 'D3D12', 21: 'Vulkan', 17: 'OpenGL Core'}

for game in sys.argv[1:]:
    files = glob.glob(os.path.join(game, '*_Data', 'globalgamemanagers'))
    if not files:
        print(f'{game}: no *_Data/globalgamemanagers (not a Unity game?)')
        continue
    data = open(files[0], 'rb').read()
    lists = []
    for off in range(8, len(data) - 16, 4):
        n = struct.unpack_from('<i', data, off)[0]
        if 1 <= n <= 4 and re.fullmatch(rb'[0-9a-f]{8}', data[off - 8:off]):
            apis = struct.unpack_from(f'<{n}i', data, off + 4)
            if all(a in API for a in apis) and len(set(apis)) == n:
                lists.append(', '.join(API[a] for a in apis))
    print(f'{os.path.basename(os.path.normpath(game))}: {lists[0] if len(lists) == 1 else lists or "not found"}')
