#!/usr/bin/env python3
"""stack_names.py <d3d11.map> [vk_events.txt | 0xOFFSET...]

Puts the functions to the addresses vk_events.txt has of a thread that kept a
lock while the game presented nothing (dx12/Bridge.cpp, note_stall): every
"d3d11.dll[mods]+0xOFFSET" of the file, or the offsets given, as the function
of the map that the offset is in and how far into it.

The map has to be the one of the build the DLL is of: qaqr/build.ps1 leaves it
next to the DLL as d3d11.map, and the line with the addresses says which
version the DLL is. Names are as the linker has them; undname of Visual Studio
makes them readable. A function the compiler put inside another has no name of
its own, and functions with identical code share one address and one name.
"""
import bisect
import re
import sys


def read_map(path):
    base = None
    functions = []
    with open(path, encoding='utf-8', errors='replace') as lines:
        for line in lines:
            if base is None:
                found = re.match(r'\s*Preferred load address is ([0-9a-fA-F]+)', line)
                if found:
                    base = int(found.group(1), 16)
                continue
            # 0001:001a2e80  ?VkModsDraw@@...  00000001801a3e80 f   VkDrawPath.obj
            found = re.match(r'\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s+f\s', line)
            if found:
                functions.append((int(found.group(2), 16) - base, found.group(1)))
    functions.sort()
    return functions


def name(functions, offset):
    at = bisect.bisect_right(functions, (offset, '￿')) - 1
    if at < 0:
        return '0x%x: before every function of the map' % offset
    start, symbol = functions[at]
    return '0x%x: %s+0x%x' % (offset, symbol, offset - start)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    functions = read_map(sys.argv[1])
    if not functions:
        sys.exit('no functions in ' + sys.argv[1])
    if sys.argv[2].lower().startswith('0x'):
        for offset in sys.argv[2:]:
            print(name(functions, int(offset, 16)))
        return
    with open(sys.argv[2], encoding='utf-8', errors='replace') as lines:
        for line in lines:
            offsets = re.findall(r'd3d11\.dll\[mods\]\+0x([0-9a-fA-F]+)', line)
            if not offsets:
                continue
            print(line.split('  ', 2)[0].strip() + '  ' + (re.search(r'Thread \d+', line) or re.search(r'', line)).group(0))
            for offset in offsets:
                print('    ' + name(functions, int(offset, 16)))


if __name__ == '__main__':
    main()
