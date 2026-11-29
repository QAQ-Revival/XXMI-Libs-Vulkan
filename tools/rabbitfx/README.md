# RabbitFX for the Vulkan runtime

The Vulkan runtime reads `RabbitFX.vkini` in place of `RabbitFX.ini` of the same folder; the
D3D11 DLLs never read a `.vkini`. `RabbitFX.vkini` is made from the `RabbitFX.ini` the D3D11
DLLs load, which is not changed: its D3D11 part is copied byte for byte and the Vulkan
sections are appended.

## Make it

```
python -I build_vkini.py "<EFMI>\Mods\UI\RabbitFX -ENDMI-\RabbitFX.ini" <out>\RabbitFX.vkini
```

`<EFMI>` is the importer folder of the game. Make the file somewhere else and copy it next to
`RabbitFX.ini` when deploying: it goes with a Vulkan DLL that knows what it uses. When
`RabbitFX.ini` changes (an update of RabbitFX, or QAQM rewriting its persisted variables),
make it again. The script stops when an anchor it needs is not found once: change the
script for the new structure then, never the output by hand.

## Check it

```
python -I lint_rfx.py "<EFMI>\Mods\UI\RabbitFX -ENDMI-" <out>\RabbitFX.vkini
```

It prints `problems: 0` and exits with 0 when the `.ini` files of the folder (which the D3D11
DLLs load) have none of the Vulkan-only syntax, every line of `RabbitFX.ini` is in the
`.vkini` in order, and the command lists of the `.vkini` have balanced if/endif and only run
sections and use variables that exist, SetTextures sets t70-t72 and y172, both groups that
give the filter_index values have their `vk_material_textures`, and nothing of the editions
before it (the command lists that put the textures on the game's slots, `if dx12`) is left.

## How the Vulkan part works

The game's pixel shaders are not patched for t70-t72. `[ShaderRegexRabbitFXMainVulkan]` and
`[ShaderRegexRabbitFXShadowVulkan]` give them filter_index 1718.1 / 1718.2 by what they
declare, and their `vk_material_textures` lines tell the runtime: in a draw of a mod with such
a pixel shader, while y172 is not 0, put what the mod has at t70 (diffuse), t71 (light map,
Main only) and t72 (normal map) on the game's texture of the material each takes the place of
(`material_slots` of `DirectX11/vk/VkDrawPath.cpp` says which). That is what the mod has at
that draw, whether `SetTextures` set it or the mod itself, so setting one again, reading it
back and setting back what was there or nothing all hold as on D3D11. t60 (glow) and t61 (FX
mask) are read by the SPIR-V patches of the other groups. t73 and t74 have no place yet.

The censor (`w172`, the key of `[KeyCensor]`) is the SPIR-V patch of
`[ShaderRegexRabbitFXCensorVulkan]`: in a pixel shader of the game that fades by discarding
pixels by the noise of their place, that discard is left out while w172 is not 0. The group
declares no texture, so with it every draw of a mod whose pixel shader a group of the file
patches is made with the patched shader, not only the draws with a glow or FX map set. As all
SPIR-V patches it is in the draws of mods only: a character no mod draws still fades. Its
pattern was made from the game's two-output and five-output shaders; of the shaders without a
colour output it patches those that have the discard in the same form.

## Try it

```
cd tools/harness/vk
bash setup.sh run <d3d11.dll>
bash rabbitfx.sh "<EFMI>\Mods\UI\RabbitFX -ENDMI-\RabbitFX.ini"
```

draws the cases of `tools/harness/vk/rabbitfx/make_cases.py` with the `.vkini` made of that
`RabbitFX.ini` (or a `.vkini` given as it is) and prints `RABBITFX OK` when all pass.
