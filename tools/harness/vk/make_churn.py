# make_churn.py <folder>: churn_a0.dds to churn_a7.dds and churn_b0.dds to
# churn_b7.dds for churn.sh, R8G8B8A8_UNORM textures of 1024x1024 with one
# level (4 MB each). All are one colour but for their first texel, which is
# another in each, so that no two files are the same and none is loaded once
# for two sections, and so that the middle, which is all the shader of the
# harness samples, is the same in all of them.
import struct
import sys

SIZE = 1024
DXGI_FORMAT_R8G8B8A8_UNORM = 28

header = struct.pack('<4sIIIIIII44s', b'DDS ', 124, 0x1 | 0x2 | 0x4 | 0x8 | 0x1000, SIZE, SIZE, SIZE * 4, 0, 1, b'\0' * 44)
# DDS_PIXELFORMAT with the DX10 FourCC, then caps
header += struct.pack('<II4sIIIII', 32, 0x4, b'DX10', 0, 0, 0, 0, 0)
header += struct.pack('<IIIII', 0x1000, 0, 0, 0, 0)
# DDS_HEADER_DXT10: format, 2D, no flags, one array slice
header += struct.pack('<IIIII', DXGI_FORMAT_R8G8B8A8_UNORM, 3, 0, 1, 0)

texels = bytes([200, 150, 120, 255]) * (SIZE * SIZE - 1)
for n in range(16):
    with open('%s/churn_%s%d.dds' % (sys.argv[1], 'ab'[n // 8], n % 8), 'wb') as out:
        out.write(header)
        out.write(bytes([n, 255 - n, 0, 255]))
        out.write(texels)
