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
sections and use variables that exist.
