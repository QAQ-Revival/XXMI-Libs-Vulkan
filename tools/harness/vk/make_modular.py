# make_modular.py [out folder, default case/Mods]: the binary files the test_modular_*.ini
# cases read. They are kept in case/Mods as they are: run it again only when a case needs
# other data. The meshes are the three triangles every case draws parts of, in the
# streams of the game's draw of --modular (positions and colours of 16 bytes, bone
# indices of 12), and the PNG files the menu and the textures are made of. The PNG
# files have the ending .buf, as some of those of the mods do (git ignores *.png).
import os
import struct
import sys
import zlib

out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), 'case', 'Mods')


def write(name, data):
    with open(os.path.join(out, name), 'wb') as f:
        f.write(data)


def floats(*values):
    return struct.pack('<%df' % len(values), *values)


# Vertices 0-2 are a big triangle over the picture's middle and the corner sample, 3-5 one
# around the middle only, 6-8 one around the corner sample only (see harness.cpp)
positions = [(-0.95, -0.95), (0.95, -0.95), (0.0, 0.95),
             (-0.1, -0.1), (0.1, -0.1), (0.0, 0.2),
             (-0.8, -0.85), (-0.6, -0.85), (-0.7, -0.7)]
colours = [(1, 0, 0, 1)] * 3 + [(0, 1, 0, 1)] * 3 + [(0, 0, 1, 1)] * 3

write('mod_pos.buf', b''.join(floats(x, y, 0.5, 0) for x, y in positions))
write('mod_col.buf', b''.join(floats(*c) for c in colours))
write('mod_col_black.buf', bytes(9 * 16))
write('mod_col_white.buf', b''.join(floats(1, 1, 1, 1) for _ in range(9)))
# The bone indices of 12 bytes the game's pipeline reads, all of the first bone
write('mod_blend12.buf', bytes(9 * 12))
# As the mods that need more than 256 bones have them: 16-bit indices, where the shader
# takes the bone from the high byte; the first of the 8 other bytes is not read
write('mod_blend16.buf', b''.join(struct.pack('<4H8x', (n // 3) * 256, 0, 0, 0) for n in range(9)))
write('mod_ib9.buf', struct.pack('<9H', 0, 1, 2, 3, 4, 5, 0, 1, 2))
write('mod_ib3.buf', struct.pack('<3H', 0, 1, 2))
# The bones a skeleton of the mod has: the ones after the first two are red, green and blue
write('mod_bones.buf', b''.join(floats(*c) for c in [(0, 0, 0, 1)] * 3 + [(1, 0, 0, 1), (0, 1, 0, 1), (0, 0, 1, 1)]))

# A triangle that moves with a shape key: where it is around the corner sample and where it
# is around the opposite corner of the picture. A key of a half puts it around the middle
base = [(-0.8, -0.85), (-0.6, -0.85), (-0.7, -0.7)]
key = [(0.6, 0.75), (0.8, 0.75), (0.7, 0.9)]
write('shape_base.buf', b''.join(floats(x, y, 0.5, 0) for x, y in base))
write('shape_key.buf', b''.join(floats(x, y, 0.5, 0) for x, y in key))


def png(width, height, rgba):
    rows = b''.join(b'\x00' + bytes(rgba) * width for _ in range(height))

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)

    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(rows, 9)) + chunk(b'IEND', b''))


# The menu: a panel and an icon that is half transparent
write('menu_panel.buf', png(16, 24, (200, 120, 30, 255)))
write('menu_icon.buf', png(16, 16, (255, 255, 0, 128)))
# Textures a mod puts together: its container, written by the compute shader, and two inputs
write('synth_container.buf', png(64, 64, (0, 0, 0, 255)))
write('synth_a.buf', png(16, 16, (200, 40, 40, 255)))
write('synth_b.buf', png(16, 16, (40, 40, 200, 255)))


def crc32c(data):
    # What the DLL takes the hash of a region of a buffer by (crc32c_hw with a seed of 0)
    crc = 0xffffffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return ~crc & 0xffffffff


# The region of the vertex stream of bone indices (stride 12) of the game's draw of 6 indices that
# a D3D11 hash is of: from the vertex the draw starts at, for (3 * indices + 10) / 20 + 3 vertices,
# which here are the 4 vertices that there are. With --vertex-offset (harness.cpp) its bytes are
# (n * 7 + 3) & 255, and test_modular_vbregion.ini has the hash of them in its sections.
region = bytes((n * 7 + 3) & 255 for n in range(12 * ((3 * 6 + 10) // 20 + 3)))
assert len(region) == 48
region_hash = '%08x' % crc32c(region)
assert crc32c(struct.pack('<6H', 0, 1, 2, 0, 2, 3)) == 0xf9cebfae
ini = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'case', 'tests', 'test_modular_vbregion.ini')
if os.path.exists(ini):
    with open(ini) as f:
        text = f.read()
    other_hash = '%08x' % (int(region_hash, 16) ^ 1)
    assert 'hash = ' + region_hash in text and 'hash = ' + other_hash in text, (
        'test_modular_vbregion.ini has not the hash %s of the region and %s' % (region_hash, other_hash))
print('the hash of the region of vb2 in test_modular_vbregion: ' + region_hash)
