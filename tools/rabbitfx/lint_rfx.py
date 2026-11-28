"""Static checks of the WP3 RabbitFX files (read-only).

    python -I lint_rfx.py <RabbitFX folder as deployed> <RabbitFX.vkini>

1. The files the DX11 DLLs load (*.ini of the folder) have none of the Vulkan-only syntax.
2. RabbitFX.vkini is RabbitFX.ini plus the insertions of build_vkini.py and the appended part:
   every line of RabbitFX.ini is in it, in order.
3. In RabbitFX.vkini every command list section has balanced if/endif, every run target and
   every $variable of its own namespace exists.
"""
import os, re, sys

VK_ONLY = re.compile(r'(?i)\bdx12\b|->srv_(?:sampled|original_format|set|dimension)\b|SpirvPattern|\b[pv]s-t\[')


def sections(text):
    out, name = {}, None
    for line in text.split('\n'):
        s = line.strip()
        if s.startswith('['):
            name = s[1:s.index(']')]
            out.setdefault(name, [])
        elif name is not None and s and not s.startswith(';'):
            out[name].append(s)
    return out


def main():
    folder, vk = sys.argv[1], sys.argv[2]
    bad = 0
    for f in sorted(os.listdir(folder)):
        if f.lower().endswith('.ini'):
            for n, line in enumerate(open(os.path.join(folder, f), encoding='utf-8').read().split('\n'), 1):
                if not line.strip().startswith(';') and VK_ONLY.search(line):
                    print(f'DX11-loaded {f}:{n}: Vulkan-only syntax: {line.strip()}'); bad += 1
    base = open(os.path.join(folder, 'RabbitFX.ini'), encoding='utf-8').read().replace('\r', '').split('\n')
    vtext = open(vk, encoding='utf-8').read().replace('\r', '')
    vlines = vtext.split('\n')
    j = 0
    for line in base:
        while j < len(vlines) and vlines[j] != line:
            j += 1
        if j == len(vlines):
            print('vkini lost a line of RabbitFX.ini:', line[:80]); bad += 1; break
        j += 1
    secs = sections(vtext)
    lower = {k.lower() for k in secs}
    declared = set()
    for s in secs.get('Constants', []):
        m = re.match(r'(?i)global\s+(?:persist\s+)?\$(\w+)', s)
        if m:
            declared.add(m.group(1).lower())
    for name, lines in secs.items():
        if not (name.lower().startswith(('commandlist', 'textureoverride', 'key', 'present'))
                or (name.lower().startswith('shaderregex') and '.' not in name)):
            continue
        depth = 0
        for s in lines:
            k = s.split('=')[0].strip().lower() if '=' in s else s.split()[0].lower()
            if k == 'if' or s.lower().startswith('if '):
                depth += 1
            elif s.lower() == 'endif':
                depth -= 1
                if depth < 0:
                    print(f'[{name}]: endif without if'); bad += 1; depth = 0
            m = re.match(r'(?i)(?:post\s+)?run\s*=\s*(\S+)', s)
            if m and '\\' not in m.group(1) and m.group(1).lower() not in lower:
                print(f'[{name}]: run target {m.group(1)} missing'); bad += 1
            for v in re.findall(r'(?<![\\\w])\$(\w+)', s):
                if v.lower() not in declared:
                    print(f'[{name}]: ${v} not declared'); bad += 1
        if depth:
            print(f'[{name}]: {depth} if without endif'); bad += 1
    print('problems:', bad)
    sys.exit(1 if bad else 0)


main()
