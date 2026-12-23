import re
import sys
from pathlib import Path


def require(condition, message):
    if not condition:
        sys.exit(f"{backend} {mode}: {message}")


directory, backend, mode = sys.argv[1:]
directory = Path(directory)
output = (directory / f"{mode}.out").read_text(errors="replace")
log = (directory / f"{mode}.log").read_text(errors="replace")
native = backend == "native"
require(("created on the native Vulkan shim" in log) == native and
        ("created on the D3D11 shim" in log) != native, "incorrect host")
require("frames: 160" in output.splitlines(), "expected 160 presents")

chains = [tuple(map(int, m)) for m in re.findall(
    r"^(?:swapchain|resized at 80): (\d+) x (\d+), (\d+) images$", output, re.M)]
require(len(chains) == (2 if mode == "resize" else 1), f"unexpected swapchains {chains}")
origins = [tuple(map(int, m)) for m in re.findall(r"^client origin: (-?\d+) (-?\d+)$", output, re.M)]
require(len(origins) == len(set(origins)) == len(chains), f"unexpected client origins {origins}")
if mode == "resize":
    require(chains[1][:2] == tuple(v * 3 // 4 for v in chains[0][:2]), "wrong resized client extent")
counts = [tuple(map(int, m)) for m in re.findall(r"^image (\d+) presents: (\d+)$", output, re.M)]
for _, _, images in chains:
    generation, counts = counts[:images], counts[images:]
    # --rotate presents no image twice in a row; which images the driver hands
    # out is its own choice
    presents = sum(n for i, n in generation)
    require([i for i, n in generation] == list(range(images)) and
            sum(n >= 2 for i, n in generation) >= 2 and
            all(n <= (presents + 1) // 2 for i, n in generation),
            f"image coverage {generation}")
require(not counts, "unexpected image counts")

# The D3D12 boundary pass evaluates frame-state assignments but skips the draw and store.
# Its presentation pass takes the same snapshot and runs both GPU operations.
pre = re.split(r"^3DMigoto\s+\[Present\] \$frames = \$frames \+ 1$", log, flags=re.M)[1:]
# A frame that no picture was presented of has what the boundary pass left run
# without one when the next ends: its copy of bb does nothing, and what is read
# back is of the picture before. vk_events.txt counts those frames.
samples = [[] for _ in chains]
phase = 0
without_picture = 0
moved_before_resize = False
for block in pre:
    if not re.search(r"^3DMigoto\s+\[Present\] run = customshaderpresentdraw$", block, re.M):
        require(not native, "native present omitted the draw")
        continue
    if not re.search(r"^3DMigoto\s+\[Present\] resourcepresentcopy = copy bb\n(?:(?!3DMigoto)[^\n]*\n)*3DMigoto\s+performing full copy ", block, re.M):
        without_picture += 1
        continue
    # Lines of other threads, such as the log of a library load, can come
    # between an expression and its value.
    checks = {name: float(value) for name, value in re.findall(
        r"^3DMigoto\s+\[Present\] \$check_(\w+) = [^\n]*\n(?:(?!3DMigoto)[^\n]*\n)*3DMigoto\s+= ([-\d.]+)$", block, re.M)}
    values = tuple(checks.get(k) for k in ("pixels", "width", "height", "after"))
    if mode == "resize" and values[1:3] == chains[1][:2]:
        phase = 1
    expected = (3, *chains[phase][:2], 2)
    require(values == expected, f"expected {expected}, read {values}")
    origin = (checks.get("origin_x"), checks.get("origin_y"))
    # The last asynchronous D3D12 present can read the moved HWND before the swapchain changes.
    if moved_before_resize:
        require(phase == 1, "old swapchain persisted after the window moved")
    if not native and mode == "resize" and phase == 0 and origin == origins[1]:
        moved_before_resize = True
    else:
        require(origin == origins[phase], f"expected client origin {origins[phase]}, read {origin}")
    if native:
        scaled = (checks["scaled_x"], checks["scaled_y"])
        require(tuple(map(round, scaled)) == origin, f"normalized cursor gave origin {scaled}, expected {origin}")
    samples[phase].append(values)
events = (directory / "vk_events.txt").read_text(errors="replace").split("\n=== ")[-1]
noted = [int(n) for n in re.findall(r"had no picture presented when the next ended: .*\((\d+) such frames so far", events)]
# Only the first 20 are noted
require(without_picture == (noted[-1] if noted else 0) or (without_picture > 20 and len(noted) == 20),
        f"{without_picture} runs without a picture, vk_events.txt has {noted[-1:]}")
require(not native or not without_picture, "native present ran without a picture")
for chain, group in zip(chains, samples):
    require(len(group) >= 2 * chain[2], f"only {len(group)} readbacks at {chain[:2]}")
    if native:
        require(len(group) == 160 // len(chains), f"wrong number of readbacks at {chain[:2]}")
if native:
    # With initialization delay -1 the first pre sees FRAME_NUMBER 0.
    # Frame actions increment it before post, including on the last present.
    for name, first in (("frames", 1), ("posts", 1), ("frame_number", 0)):
        values = [float(v) for v in re.findall(
            rf"^3DMigoto\s+\[Present\] \$check_{name} = [^\n]*\n(?:(?!3DMigoto)[^\n]*\n)*3DMigoto\s+= ([-\d.]+)$", log, re.M)]
        require(values == list(range(first, first + 160)), f"$check_{name}: {values}")
        print(f"{mode} {backend}: final $check_{name} = {values[-1]:g}")
summary = "".join(f"pixels={p:g} width={w:g} height={h:g} after={a:g}\n"
                  for group in samples for p, w, h, a in group[:1])
print(f"{mode} {backend}: {summary}", end="")
(directory / f"{mode}.values").write_text(summary)
