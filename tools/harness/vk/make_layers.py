# make_layers.py <out folder>: the textures test_modular_dispatch_state.ini puts together, as large
# as those of the body of a character mod (4096x2048 RGBA8, 32 MB each on the GPU): PNG files of one
# colour each, with the ending .buf as make_modular.py has them. setup.sh makes them in the run
# folder, as they are 33 KB each and seven of them.
import os
import struct
import sys
import zlib

WIDTH, HEIGHT = 4096, 2048

# The layers, and what the compositions of the case are to come out as: the first has a second
# layer bound that is blended by 0, the second one layer, the third two blended by a half
LAYERS = {
    'dispatch_one_base': (200, 150, 120, 255),
    'dispatch_one_over': (90, 50, 30, 255),
    'dispatch_two_base': (128, 128, 128, 255),
    'dispatch_three_base': (40, 80, 120, 255),
    'dispatch_three_over': (200, 40, 60, 255),
    'dispatch_container_one': (0, 0, 0, 255),
    'dispatch_container_two': (0, 0, 1, 255),
    'dispatch_container_three': (0, 1, 0, 255),
}


def png(width, height, rgba):
    row = b'\x00' + bytes(rgba) * width
    packer = zlib.compressobj(9)
    data = b''.join(packer.compress(row) for _ in range(height)) + packer.flush()

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)

    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))
            + chunk(b'IDAT', data) + chunk(b'IEND', b''))


out = sys.argv[1]
for name, colour in LAYERS.items():
    with open(os.path.join(out, name + '.buf'), 'wb') as f:
        f.write(png(WIDTH, HEIGHT, colour))
