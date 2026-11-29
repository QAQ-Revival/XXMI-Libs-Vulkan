// What three textures of 4096x2048 hold, by squares of 256 texels: a thread for each square of
// each texture (dispatch = 16, 8, 3) counts the texels that are not the colour the texture is to
// have all over (IniParams 70 to 72), and those of them that are one of the other colours in
// play (IniParams 70 to 78: what the three are to hold, the layers they are made of, and what
// the merge writes to its second texture), which is what a composition made with the layers,
// the weights or the output of another comes out as. Into a texture of 48x8, a texel for each
// square: x the wrong texels, y those of another colour in play.
Texture2D<float4> result0 : register(t40);
Texture2D<float4> result1 : register(t41);
Texture2D<float4> result2 : register(t42);
RWTexture2D<float4> blocks : register(u5);

Texture1D<float4> IniParams : register(t120);

bool same(float4 a, float4 b)
{
	return !any(abs(a - b) > 0.75 / 255);
}

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float4 want = IniParams[70 + id.z];
	uint wrong = 0, known = 0;

	for (uint y = 0; y < 256; y++) {
		for (uint x = 0; x < 256; x++) {
			int3 at = int3(id.xy * 256 + uint2(x, y), 0);
			float4 got = id.z == 0 ? result0.Load(at) : id.z == 1 ? result1.Load(at) : result2.Load(at);
			if (same(got, want))
				continue;
			wrong++;
			for (uint other = 70; other < 79; other++) {
				if (same(got, IniParams[other])) {
					known++;
					break;
				}
			}
		}
	}
	blocks[uint2(id.x + id.z * 16, id.y)] = float4(wrong, known, 0, 1);
}
