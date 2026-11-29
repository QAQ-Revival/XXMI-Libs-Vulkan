"""The files of the RabbitFX cases of rabbitfx.sh: solid-colour RGBA8 DDS textures, the stub of
the QAQM persist bridge RabbitFX.ini reads, and one test ini per case in <run>/rabbitfx_cases.
Prints, for each case, its name, the pixel shader it is drawn with and the case whose middle
pixel it has to have ("-" for none: rabbitfx.sh compares those with another run).

    python make_cases.py <run folder>
"""
import os, struct, sys

W = H = 4
DIFFUSE = (60, 120, 200, 255)
GLOW = (204, 51, 51, 255)
MASK_CUT = (255, 255, 255, 0)
MASK_KEEP = (255, 255, 255, 255)


def dds(path, rgba):
    hdr = bytearray(128)
    hdr[0:4] = b'DDS '
    struct.pack_into('<7I', hdr, 4, 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x8, H, W, W * 4, 0, 1)
    struct.pack_into('<2I4s', hdr, 76, 32, 0x4, b'DX10')
    struct.pack_into('<I', hdr, 108, 0x1000)
    dx10 = struct.pack('<5I', 28, 3, 0, 1, 0)
    with open(path, 'wb') as f:
        f.write(hdr + dx10 + bytes(rgba) * (W * H))


TEST = r'''[Constants]
global $enable_mods = 1
%HARNESS%
[ShaderRegexEnableTextureOverrides]
shader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1
if $enable_mods
    if DRAW_TYPE % 2 == 0
        CheckTextureOverride = ib
    endif
endif

[ResourceTestVB]
type = Buffer
stride = 32
filename = tri_vb.buf

[ResourceTestIB]
type = Buffer
format = DXGI_FORMAT_R16_UINT
filename = tri_ib.buf

[ResourceRfxDiffuse]
filename = rfx_diffuse.dds
[ResourceRfxGlow]
filename = rfx_glow.dds
[ResourceRfxCut]
filename = rfx_cut.dds
[ResourceRfxKeep]
filename = rfx_keep.dds
[ResourceRfxPrevious]
[ResourceRfxReadBack]

[TextureOverrideHarnessRegion]
hash = f9cebfae
match_index_count = 6
if DRAW_TYPE == 4
    handling = skip
    vb0 = ref ResourceTestVB
    ib = ref ResourceTestIB
%BODY%
    drawindexedinstanced = 3, INSTANCE_COUNT, 0, 0, FIRST_INSTANCE
endif
'''

DRAW = '    drawindexedinstanced = 3, INSTANCE_COUNT, 0, 0, FIRST_INSTANCE\n'
SET_DIFFUSE = '    Resource\\RabbitFX\\Diffuse = ref ResourceRfxDiffuse\n    run = CommandList\\RabbitFX\\SetTextures\n'
SET_GLOW_AS_DIFFUSE = '    Resource\\RabbitFX\\Diffuse = ref ResourceRfxGlow\n    run = CommandList\\RabbitFX\\SetTextures\n'
GATE = '    if (ps == $\\RabbitFX\\RabbitFXMain || ps == $\\RabbitFX\\RabbitFXShadow) && DRAW_TYPE == 4\n'

# name: (pixel shader, case whose middle pixel it has, body[, harness arguments])
CASES = {
    # The cases of the edition with SetTexturesVulkan, which the others are compared with
    'none': ('main_v2', '-', ''),
    'diffuse': ('main_v2', '-', SET_DIFFUSE),
    'glowtex': ('main_v2', '-', SET_GLOW_AS_DIFFUSE),
    'glow': ('main_v2', '-', SET_DIFFUSE + '    Resource\\RabbitFX\\GlowMap = ref ResourceRfxGlow\n'
             '    $\\RabbitFX\\h = 120.0\n    $\\RabbitFX\\s = -20.0\n    $\\RabbitFX\\v = 10.0\n'
             '    $\\RabbitFX\\brightness = 0.8\n    run = CommandList\\RabbitFX\\Run\n'),
    'cut': ('main_v2', '-', SET_DIFFUSE + '    Resource\\RabbitFX\\FXMap = ref ResourceRfxCut\n    run = CommandList\\RabbitFX\\Run\n'),
    'keep': ('main_v2', 'diffuse', SET_DIFFUSE + '    Resource\\RabbitFX\\FXMap = ref ResourceRfxKeep\n    run = CommandList\\RabbitFX\\Run\n'),
    # a second part in the same scope without textures has the game's
    'leak': ('main_v2', 'none', SET_DIFFUSE + '    Resource\\RabbitFX\\GlowMap = ref ResourceRfxGlow\n    run = CommandList\\RabbitFX\\Run\n'
             + DRAW + '    run = CommandList\\RabbitFX\\SetTextures\n    run = CommandList\\RabbitFX\\Run\n'),
    # a mod that gates on the filter itself, as Snowshine, Akekuri and Fluorite do
    'gated': ('main_v2', 'diffuse', GATE + '    ' + SET_DIFFUSE.replace('\n    ', '\n        ') + '    endif\n'),
    # The mod sets t70 itself: Akekuri (with Run) and Fluorite (without)
    'direct70': ('main_v2', 'diffuse', GATE + '        ps-t70 = ref ResourceRfxDiffuse\n        y172 = 1\n'
                 '        run = CommandList\\RabbitFX\\Run\n    endif\n'),
    'direct70_norun': ('main_v2', 'diffuse', '    ps-t70 = ref ResourceRfxDiffuse\n    y172 = 1\n'),
    'direct70_shadow': ('shadow_v2', 'diffuse', '    ps-t70 = ref ResourceRfxDiffuse\n    y172 = 1\n'),
    # not while y172 is 0, as the shader RabbitFX patches on D3D11
    'noscope70': ('main_v2', 'none', '    ps-t70 = ref ResourceRfxDiffuse\n'),
    # The palette of Ardelia, LastRite and Xaihi: after SetTextures and Run, t70 is saved, set
    # to another, drawn with and set back. The one set after SetTextures is drawn with ...
    'bake70': ('main_v2', 'diffuse', SET_GLOW_AS_DIFFUSE + '    run = CommandList\\RabbitFX\\Run\n'
               '    ResourceRfxPrevious = ref ps-t70\n    ps-t70 = ref ResourceRfxDiffuse\n'),
    # ... and what was read back of t70, SetTextures's, after it is set back
    'bake70_restore': ('main_v2', 'glowtex', SET_GLOW_AS_DIFFUSE + '    run = CommandList\\RabbitFX\\Run\n'
                       '    ResourceRfxPrevious = ref ps-t70\n    ps-t70 = ref ResourceRfxDiffuse\n' + DRAW
                       + '    ps-t70 = ref ResourceRfxPrevious\n'),
    # What was read back is nothing, and set back it leaves nothing for the next draw
    'null_restore': ('main_v2', 'none', '    y172 = 1\n    ResourceRfxPrevious = ref ps-t70\n'
                     '    ps-t70 = ref ResourceRfxDiffuse\n' + DRAW + '    ps-t70 = ref ResourceRfxPrevious\n'),
    # t73 and t74 have no place on Vulkan: left out ...
    'ignore7374': ('main_v2', 'none', '    ps-t73 = ref ResourceRfxDiffuse\n    ps-t74 = ref ResourceRfxGlow\n    y172 = 1\n'),
    # ... but read back and set back as they were set
    'readback73': ('main_v2', 'diffuse', '    ps-t73 = ref ResourceRfxDiffuse\n    y172 = 1\n'
                   '    ResourceRfxReadBack = ref ps-t73\n    ps-t73 = null\n    ps-t73 = ref ResourceRfxReadBack\n'
                   '    ResourceRfxReadBack = ref ps-t73\n    ps-t70 = ref ResourceRfxReadBack\n'),
    # what the mod sets at the game's texture itself gives way to t70, as on D3D11
    'virtual_over_real': ('main_v2', 'diffuse', SET_DIFFUSE + '    ps-t0 = ref ResourceRfxGlow\n'),
    # The first texture the shader samples is BC5 (a normal map) until a 4x4 stand-in takes its
    # place halfway: the diffuse stays on the second
    'standin': ('material', 'diffuse', SET_DIFFUSE, '--standin'),
    # Only t70 and y172 set for the game's draw, which the mod neither draws nor skips: the game's
    # mesh with the mod's diffuse
    'bindonly70': ('main_v2', 'diffuse', '    ps-t70 = ref ResourceRfxDiffuse\n    y172 = 1\n', None),
    # The censor: a shader that discards by the game's noise has nothing drawn, as where the
    # cutout discards ...
    'dither': ('dither_v2', 'cut', ''),
    # ... and with the censor on it draws what the shader without the discard does, in a draw
    # the mod has set nothing of RabbitFX for
    'dither_censor': ('dither_v2', 'none', '    $\\QAQM\\Persist\\Bridge_f42d98925953\\censor = 1\n'),
}

BRIDGE = 'namespace = QAQM\\Persist\\Bridge_f42d98925953\n\n[Constants]\nglobal $censor = 0\n'


def main():
    run = sys.argv[1]
    mods = os.path.join(run, 'Mods')
    dds(os.path.join(mods, 'rfx_diffuse.dds'), DIFFUSE)
    dds(os.path.join(mods, 'rfx_glow.dds'), GLOW)
    dds(os.path.join(mods, 'rfx_cut.dds'), MASK_CUT)
    dds(os.path.join(mods, 'rfx_keep.dds'), MASK_KEEP)
    open(os.path.join(mods, 'rfx_bridge_stub.ini'), 'w', newline='\n').write(BRIDGE)
    case_dir = os.path.join(run, 'rabbitfx_cases')
    os.makedirs(case_dir, exist_ok=True)
    for name, case in CASES.items():
        ps, want, body = case[:3]
        test = TEST
        # None in place of the harness arguments: the game's draw, which the section neither
        # skips nor draws in place of
        if len(case) > 3 and case[3] is None:
            test = test.replace('    handling = skip\n    vb0 = ref ResourceTestVB\n    ib = ref ResourceTestIB\n', '')
            test = test.replace('%BODY%\n' + DRAW, '%BODY%\n')
        harness = '; harness: %s\n' % case[3] if len(case) > 3 and case[3] else ''
        open(os.path.join(case_dir, name + '.ini'), 'w', newline='\n').write(
            test.replace('%HARNESS%\n', harness).replace('%BODY%\n', body))
        print(name, ps, want)


if __name__ == '__main__':
    main()
