"""Make RabbitFX.vkini, the Vulkan edition of the local RabbitFX.ini.

    python -I build_vkini.py <RabbitFX.ini> <out RabbitFX.vkini>

The output is the input with a line after the first that says it was made from it, and the
Vulkan sections appended. The DX11 parts are copied byte for byte: the Vulkan DLL also runs
D3D11 games, and then this file stands in for RabbitFX.ini there too. What the Vulkan part
goes by of RabbitFX.ini (t70-t72 and y172 of SetTextures, the filter_index values,
CommandListClean and CommandListCleanTextures) lint_rfx.py checks is there.
"""
import sys

MARK = '; RabbitFX Vulkan edition: generated from RabbitFX.ini by tools/rabbitfx/build_vkini.py, do not edit by hand'

# --- appended Vulkan sections ---------------------------------------------------------

COMMANDS = r'''
; Vulkan -----------------------------------------------
;
; Only the Vulkan DLL reads this file (RabbitFX.vkini in place of RabbitFX.ini).
; What the DX11 patterns do by patching the game's shaders is done here as follows:
; - [ShaderRegexRabbitFXMainVulkan] and [...ShadowVulkan] give the game's pixel
;   shaders filter_index 1718.1 / 1718.2 by what they declare, so that
;   "ps == $RabbitFXMain" and the cleaning after the draw work as on DX11.
; - Diffuse, light map and normal map at t70, t71 and t72 with y172 set, by
;   SetTextures or by a mod itself, take the place of the game's own textures
;   of the material in a draw of a mod: vk_material_textures of those two
;   groups says so, and the Vulkan DLL finds which of the game's they are for.
; - Glow / HSV / brightness (t60), the FX cutout (t61) and the censor (w172) are
;   SPIR-V patches. They are in the draws of mods only: the Vulkan DLL never
;   makes a draw of the game's own with a patched shader, so what no mod draws
;   still fades with the censor off.
; Not on Vulkan yet: RainMap (t74) and DiscardMap (t73), which need the game's
; SPIR-V to tell their slots apart; the one-output shadow patterns
; (SimpleShadow, SimpleHairShadow etc.), but for the censor, which is for any
; pixel shader that discards by the noise.

; Which of the game's pixel shaders are Main and which of the shadow family, by
; their colour outputs as the Vulkan DLL declares them (DX11 ShaderCache of
; this game: Main 2 outputs, shadow family 5). "dcl_temps 1" at the very end
; is only in what the Vulkan DLL writes, never in D3D11 assembly.
[ShaderRegexRabbitFXMainVulkan]
shader_model = ps_5_0
filter_index = 1718.1
vk_material_textures = main diffuse=t70 lightmap=t71 normalmap=t72 when=y172

w172 = $\QAQM\Persist\Bridge_f42d98925953\censor

if x172 != 0
	post run = CommandListClean
endif
if y172 != 0
	post run = CommandListCleanTextures
endif

[ShaderRegexRabbitFXMainVulkan.Pattern]
dcl_resource_texture2d [^\n]*\n(?:dcl_[^\n]*\n)*?dcl_output o0\.xyzw\ndcl_output o1\.xyzw\ndcl_temps 1\n\z

[ShaderRegexRabbitFXShadowVulkan]
shader_model = ps_5_0
filter_index = 1718.2
vk_material_textures = shadow diffuse=t70 normalmap=t72 when=y172

w172 = $\QAQM\Persist\Bridge_f42d98925953\censor

if x172 != 0
	post run = CommandListClean
endif
if y172 != 0
	post run = CommandListCleanTextures
endif

[ShaderRegexRabbitFXShadowVulkan.Pattern]
dcl_resource_texture2d [^\n]*\n(?:dcl_[^\n]*\n)*?dcl_output o0\.xyzw\ndcl_output o1\.xyzw\ndcl_output o2\.xyzw\ndcl_output o3\.xyzw\ndcl_output o4\.xyzw\ndcl_temps 1\n\z
'''

DECL_MAIN = r'dcl_output o0\.xyzw\ndcl_output o1\.xyzw\ndcl_temps 1\n\z'
DECL_MAIN_OR_SHADOW = r'dcl_output o0\.xyzw\ndcl_output o1\.xyzw\n(?:dcl_output o2\.xyzw\ndcl_output o3\.xyzw\ndcl_output o4\.xyzw\n)?dcl_temps 1\n\z'

UV_DECL = {
    'V2': r'^%zz_in_loc0 = OpVariable %zz_ptr_Input_v2float Input$',
    'V4': r'^%zz_in_loc0 = OpVariable %zz_ptr_Input_v4float Input$',
}


def uv_load(var, width):
    if width == 'V2':
        return f'${{{var}}} = OpLoad %zz_v2float %zz_in_loc0\\n\n'
    return (f'${{{var}}}4 = OpLoad %zz_v4float %zz_in_loc0\\n\n'
            f'${{{var}}} = OpVectorShuffle %zz_v2float ${{{var}}}4 ${{{var}}}4 0 1\\n\n')


def fetch_block(prefix, tex, width):
    """Texel of tex at frac(uv) * size into ${prefix}tx, or skip to ${prefix}e2 when tex is unbound."""
    p = prefix
    return (f'${{{p}img}} = OpLoad %zz_image2d_float %{tex}\\n\n'
            f'${{{p}sz}} = OpImageQuerySizeLod %zz_v2int ${{{p}img}} ${{c0}}\\n\n'
            f'${{{p}sx}} = OpCompositeExtract %zz_int ${{{p}sz}} 0\\n\n'
            f'${{{p}sy}} = OpCompositeExtract %zz_int ${{{p}sz}} 1\\n\n'
            f'${{{p}ss}} = OpIAdd %zz_int ${{{p}sx}} ${{{p}sy}}\\n\n'
            f'${{{p}bnd}} = OpINotEqual %zz_bool ${{{p}ss}} ${{c0}}\\n\n'
            f'OpSelectionMerge ${{{p}e2}} None\\n\n'
            f'OpBranchConditional ${{{p}bnd}} ${{{p}fet}} ${{{p}e2}}\\n\n'
            f'${{{p}fet}} = OpLabel\\n\n'
            + uv_load(p + 'uv', width) +
            f'${{{p}fr}} = OpExtInst %zz_v2float %zz_glsl Fract ${{{p}uv}}\\n\n'
            f'${{{p}szf}} = OpConvertSToF %zz_v2float ${{{p}sz}}\\n\n'
            f'${{{p}sc}} = OpFMul %zz_v2float ${{{p}fr}} ${{{p}szf}}\\n\n'
            f'${{{p}co}} = OpConvertFToS %zz_v2int ${{{p}sc}}\\n\n'
            f'${{{p}tx}} = OpImageFetch %zz_v4float ${{{p}img}} ${{{p}co}} Lod ${{c0}}\\n\n')


def gate_block(prefix):
    """Continue at ${prefix}chk when x172 != 0, else skip to ${prefix}e1."""
    p = prefix
    return (f'${{{p}ip}} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${{c0}} ${{c172}}\\n\n'
            f'${{{p}ini}} = OpLoad %zz_v4float ${{{p}ip}}\\n\n'
            f'${{{p}x}} = OpCompositeExtract %zz_float ${{{p}ini}} 0\\n\n'
            f'${{{p}on}} = OpFOrdNotEqual %zz_bool ${{{p}x}} ${{f0}}\\n\n'
            f'OpSelectionMerge ${{{p}e1}} None\\n\n'
            f'OpBranchConditional ${{{p}on}} ${{{p}chk}} ${{{p}e1}}\\n\n'
            f'${{{p}chk}} = OpLabel\\n\n')


def temps(prefix, extra=''):
    p = prefix
    names = ['ip', 'ini', 'x', 'on', 'e1', 'chk', 'img', 'sz', 'sx', 'sy', 'ss', 'bnd', 'e2', 'fet',
             'uv', 'uv4', 'fr', 'szf', 'sc', 'co', 'tx']
    return ' '.join(p + n for n in names) + (' ' + extra if extra else '')


def cutout_group(width):
    name = f'ShaderRegexRabbitFXCutoutVulkan{width}'
    return f'''
; FX cutout (FXMap, t61): with x172 set, the pixel is discarded where the mask's
; alpha at TEXCOORD0 is below 1 (DX11: the "Cutout" block of Main and the shadows)
[{name}]
shader_model = ps_5_0
temps = c0 c172 f0 f1 {temps('k', 'ka kcut kill ke3')}

[{name}.Pattern]
{DECL_MAIN_OR_SHADOW}

[{name}.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
dcl_resource_texture2d (float,float,float,float) t61

[{name}.SpirvPatternA]
{UV_DECL[width]}

[{name}.SpirvPatternB]
^@zz_globals$

[{name}.SpirvPatternB.Replace]
${{c0}} = OpConstant %zz_int 0\\n
${{c172}} = OpConstant %zz_int 172\\n
${{f0}} = OpConstant %zz_float 0\\n
${{f1}} = OpConstant %zz_float 1\\n
@zz_globals

[{name}.SpirvPatternC]
^@zz_entry$

[{name}.SpirvPatternC.Replace]
{gate_block('k')}{fetch_block('k', 't61', width)}${{ka}} = OpCompositeExtract %zz_float ${{ktx}} 3\\n
${{kcut}} = OpFOrdLessThan %zz_bool ${{ka}} ${{f1}}\\n
OpSelectionMerge ${{ke3}} None\\n
OpBranchConditional ${{kcut}} ${{kill}} ${{ke3}}\\n
${{kill}} = OpLabel\\n
OpKill\\n
${{ke3}} = OpLabel\\n
OpBranch ${{ke2}}\\n
${{ke2}} = OpLabel\\n
OpBranch ${{ke1}}\\n
${{ke1}} = OpLabel\\n
@zz_entry
'''


HSV = r'''${shp} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${c0} ${c217}\n
${sh} = OpLoad %zz_v4float ${shp}\n
${shx} = OpCompositeExtract %zz_float ${sh} 0\n
${shy} = OpCompositeExtract %zz_float ${sh} 1\n
${shz} = OpCompositeExtract %zz_float ${sh} 2\n
${shw} = OpCompositeExtract %zz_float ${sh} 3\n
${cr} = OpCompositeExtract %zz_float ${gtx} 0\n
${cg} = OpCompositeExtract %zz_float ${gtx} 1\n
${cb} = OpCompositeExtract %zz_float ${gtx} 2\n
${glb} = OpFOrdLessThan %zz_bool ${cg} ${cb}\n
${px} = OpSelect %zz_float ${glb} ${cb} ${cg}\n
${py} = OpSelect %zz_float ${glb} ${cg} ${cb}\n
${pz} = OpSelect %zz_float ${glb} ${fm1} ${f0}\n
${pw} = OpSelect %zz_float ${glb} ${f23} ${fm13}\n
${rlp} = OpFOrdLessThan %zz_bool ${cr} ${px}\n
${qx} = OpSelect %zz_float ${rlp} ${px} ${cr}\n
${qz} = OpSelect %zz_float ${rlp} ${pw} ${pz}\n
${qw} = OpSelect %zz_float ${rlp} ${cr} ${px}\n
${mn} = OpExtInst %zz_float %zz_glsl NMin ${py} ${qw}\n
${dd} = OpFSub %zz_float ${qx} ${mn}\n
${d6} = OpFMul %zz_float ${dd} ${f6}\n
${hn} = OpFSub %zz_float ${qw} ${py}\n
${hq} = OpFDiv %zz_float ${hn} ${d6}\n
${hh} = OpFAdd %zz_float ${hq} ${qz}\n
${ha} = OpExtInst %zz_float %zz_glsl FAbs ${hh}\n
${hu} = OpFAdd %zz_float ${shx} ${ha}\n
${hun} = OpFNegate %zz_float ${hu}\n
${hpos} = OpFOrdGreaterThanEqual %zz_bool ${hu} ${hun}\n
${hua} = OpExtInst %zz_float %zz_glsl FAbs ${hu}\n
${hfr} = OpExtInst %zz_float %zz_glsl Fract ${hua}\n
${hfn} = OpFNegate %zz_float ${hfr}\n
${hs} = OpSelect %zz_float ${hpos} ${hfr} ${hfn}\n
${h3} = OpCompositeConstruct %zz_v3float ${hs} ${hs} ${hs}\n
${t1} = OpFAdd %zz_v3float ${h3} ${koff}\n
${t2} = OpExtInst %zz_v3float %zz_glsl Fract ${t1}\n
${t3} = OpVectorTimesScalar %zz_v3float ${t2} ${f6}\n
${t4} = OpFSub %zz_v3float ${t3} ${three3}\n
${t5} = OpExtInst %zz_v3float %zz_glsl FAbs ${t4}\n
${t6} = OpFSub %zz_v3float ${t5} ${one3}\n
${t7} = OpExtInst %zz_v3float %zz_glsl NClamp ${t6} ${zero3} ${one3}\n
${t8} = OpFSub %zz_v3float ${t7} ${one3}\n
${vv} = OpFAdd %zz_float ${qx} ${shz}\n
${vv1} = OpExtInst %zz_float %zz_glsl NMin ${vv} ${f1}\n
${vv2} = OpExtInst %zz_float %zz_glsl NMax ${vv1} ${f0}\n
${ss} = OpFDiv %zz_float ${dd} ${qx}\n
${ss1} = OpFAdd %zz_float ${ss} ${shy}\n
${ss2} = OpExtInst %zz_float %zz_glsl NMax ${ss1} ${f0}\n
${r1} = OpVectorTimesScalar %zz_v3float ${t8} ${ss2}\n
${r2} = OpFAdd %zz_v3float ${r1} ${one3}\n
${r3} = OpVectorTimesScalar %zz_v3float ${r2} ${vv2}\n
${r4} = OpVectorTimesScalar %zz_v3float ${r3} ${ga}\n
${r5} = OpVectorTimesScalar %zz_v3float ${r4} ${shw}\n
${old} = OpLoad %zz_v4float %zz_out_loc0\n
${new} = OpVectorShuffle %zz_v4float ${r5} ${old} 0 1 2 6\n
OpStore %zz_out_loc0 ${new}\n
'''
HSV_TEMPS = ('shp sh shx shy shz shw cr cg cb glb px py pz pw rlp qx qz qw mn dd d6 hn hq hh ha hu hun hpos '
             'hua hfr hfn hs h3 t1 t2 t3 t4 t5 t6 t7 t8 vv vv1 vv2 ss ss1 ss2 r1 r2 r3 r4 r5 old new')


def glow_group(width):
    name = f'ShaderRegexRabbitFXGlowVulkan{width}'
    hsv = HSV.replace('\n\n', '\n').strip('\n') + '\n'
    return f'''
; Glow (GlowMap, t60) with the HSV shift and brightness of x217..w217: with x172
; set, where the glow texel's alpha is not 0 the colour output (o0.xyz) becomes
; hsv(texel) * alpha * brightness. Main only (DX11: the "Glow" block of Main).
; It is applied where the shader returns, so it holds for every write of o0.
[{name}]
shader_model = ps_5_0
temps = c0 c172 c217 f0 f1 f3 f6 fm1 f23 f13 fm13 koff three3 one3 zero3 {temps('g', 'ga gvis gapp ge3')} {HSV_TEMPS}

[{name}.Pattern]
{DECL_MAIN}

[{name}.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
dcl_resource_texture2d (float,float,float,float) t60

[{name}.SpirvPatternA]
{UV_DECL[width]}

[{name}.SpirvPatternB]
^%zz_out_loc0 = OpVariable %zz_ptr_Output_v4float Output$

[{name}.SpirvPatternC]
^@zz_globals$

[{name}.SpirvPatternC.Replace]
${{c0}} = OpConstant %zz_int 0\\n
${{c172}} = OpConstant %zz_int 172\\n
${{c217}} = OpConstant %zz_int 217\\n
${{f0}} = OpConstant %zz_float 0\\n
${{f1}} = OpConstant %zz_float 1\\n
${{f3}} = OpConstant %zz_float 3\\n
${{f6}} = OpConstant %zz_float 6\\n
${{fm1}} = OpConstant %zz_float -1\\n
${{f23}} = OpConstant %zz_float 0.666667\\n
${{f13}} = OpConstant %zz_float 0.333333\\n
${{fm13}} = OpConstant %zz_float -0.333333\\n
${{koff}} = OpConstantComposite %zz_v3float ${{f1}} ${{f23}} ${{f13}}\\n
${{three3}} = OpConstantComposite %zz_v3float ${{f3}} ${{f3}} ${{f3}}\\n
${{one3}} = OpConstantComposite %zz_v3float ${{f1}} ${{f1}} ${{f1}}\\n
${{zero3}} = OpConstantComposite %zz_v3float ${{f0}} ${{f0}} ${{f0}}\\n
@zz_globals

[{name}.SpirvPatternD]
(?<zzmain>^%zz_main = OpFunction [^\\n]*\\n(?:(?!OpFunctionEnd\\n)[^\\n]*\\n)*?)^OpReturn\\n(?=OpFunctionEnd$)

[{name}.SpirvPatternD.Replace]
${{zzmain}}{gate_block('g')}{fetch_block('g', 't60', width)}${{ga}} = OpCompositeExtract %zz_float ${{gtx}} 3\\n
${{gvis}} = OpFOrdNotEqual %zz_bool ${{ga}} ${{f0}}\\n
OpSelectionMerge ${{ge3}} None\\n
OpBranchConditional ${{gvis}} ${{gapp}} ${{ge3}}\\n
${{gapp}} = OpLabel\\n
{hsv}OpBranch ${{ge3}}\\n
${{ge3}} = OpLabel\\n
OpBranch ${{ge2}}\\n
${{ge2}} = OpLabel\\n
OpBranch ${{ge1}}\\n
${{ge1}} = OpLabel\\n
OpReturn\\n
'''


CENSOR = r'''
; Censor (w172): the game fades a character out by discarding pixels by a noise
; of the pixel's place, fract(52.9829 * fract(dot(place, ...))). With w172 not
; 0 that discard is left out (DX11: "if_z ${ini}.w" around ${discard} of Main,
; the shadows and the LOD patterns). In the game's SPIR-V the discard is the
; first test for less than 0 after that product that leads to OpKill, with
; nothing but values made in between; a shader that fades by its alpha instead
; has none and is left as it is. The group declares no texture, so every draw
; of a mod whose pixel shader a group of this file patches is made with the
; patched one, whatever the mod has set.
[ShaderRegexRabbitFXCensorVulkan]
shader_model = ps_5_0
temps = c0 c172 f0 was cip cini cw coff

[ShaderRegexRabbitFXCensorVulkan.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120

[ShaderRegexRabbitFXCensorVulkan.SpirvPatternA]
^@zz_globals$

[ShaderRegexRabbitFXCensorVulkan.SpirvPatternA.Replace]
${c0} = OpConstant %zz_int 0\n
${c172} = OpConstant %zz_int 172\n
${f0} = OpConstant %zz_float 0\n
@zz_globals

[ShaderRegexRabbitFXCensorVulkan.SpirvPatternB]
(?s)\A(?=.*?^(?<k52>%\d+) = OpConstant %zz_float 52\.98\d*$)
(?<prefix>.*?^%\d+ = OpFMul %zz_float (?:\k<k52> %\d+|%\d+ \k<k52>)\n(?:%\d+ = (?!OpLabel)[^\n]*\n){1,40}?)
(?<cond>%\d+) = OpFOrdLessThan %zz_bool (?<val>%\d+) (?<zero>%\d+)\n
(?=OpSelectionMerge (?<merge>%\d+) None\nOpBranchConditional \k<cond> (?<kill>%\d+) \k<merge>\n\k<kill> = OpLabel\nOpKill\n)

[ShaderRegexRabbitFXCensorVulkan.SpirvPatternB.Replace]
${prefix}${was} = OpFOrdLessThan %zz_bool ${val} ${zero}\n
${cip} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${c0} ${c172}\n
${cini} = OpLoad %zz_v4float ${cip}\n
${cw} = OpCompositeExtract %zz_float ${cini} 3\n
${coff} = OpFOrdEqual %zz_bool ${cw} ${f0}\n
${cond} = OpLogicalAnd %zz_bool ${was} ${coff}\n
'''


def vulkan_part():
    text = COMMANDS + CENSOR
    for w in ('V2', 'V4'):
        text += cutout_group(w)
    for w in ('V2', 'V4'):
        text += glow_group(w)
    return text


def main():
    src, out = sys.argv[1], sys.argv[2]
    raw = open(src, 'rb').read().decode('utf-8')
    crlf = '\r\n' in raw
    text = raw.replace('\r\n', '\n')
    if MARK in text:
        sys.exit('the input is already a generated file')
    lines = text.split('\n', 2)  # namespace line, version line, rest
    text = lines[0] + '\n' + MARK + '\n' + '\n'.join(lines[1:])
    text = text.rstrip('\n') + '\n' + vulkan_part()
    if crlf:
        text = text.replace('\n', '\r\n')
    open(out, 'wb').write(text.encode('utf-8'))
    print('wrote', out)


if __name__ == '__main__':
    main()
