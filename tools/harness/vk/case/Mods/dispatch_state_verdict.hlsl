// What dispatch_state_check.hlsl found, added to what it found before and made a colour the
// game's draw shows. Besides, the strip dispatch_state_small.hlsl wrote is looked at: texel n of
// the first IniParams[66].x is to hold n * 3 + IniParams[67].x. totals keeps the squares with
// wrong texels, those with texels of another colour in play, the number of checks and the wrong
// texels of the strip (started over when IniParams[68].x is set), and verdict is all one colour:
// red the wrong squares so far (of 255), blue those of another colour in play, green 1 once
// there were as many checks as IniParams[69].x and the number of them (of 255) before that,
// alpha 1 less the wrong texels of the strip (of 255).
Texture2D<float4> blocks : register(t40);
Texture2D<float> strip : register(t41);
RWTexture2D<float4> verdict : register(u5);
RWTexture2D<float> totals : register(u6);

Texture1D<float4> IniParams : register(t120);

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float wrong = 0, known = 0, checks = 1, small = 0;
	uint x, y;

	for (y = 0; y < 8; y++) {
		for (x = 0; x < 48; x++) {
			float4 block = blocks.Load(int3(x, y, 0));
			wrong += block.x > 0;
			known += block.y > 0;
		}
	}
	for (x = 0; x < (uint)IniParams[66].x; x++)
		small += strip.Load(int3(x, 0, 0)) != x * 3 + IniParams[67].x;
	if (!IniParams[68].x) {
		wrong += totals[uint2(0, 0)];
		known += totals[uint2(1, 0)];
		checks += totals[uint2(2, 0)];
		small += totals[uint2(3, 0)];
	}
	totals[uint2(0, 0)] = wrong;
	totals[uint2(1, 0)] = known;
	totals[uint2(2, 0)] = checks;
	totals[uint2(3, 0)] = small;

	float4 colour = float4(min(wrong, 255) / 255, checks >= IniParams[69].x ? 1 : checks / 255, min(known, 255) / 255,
		1 - min(small, 255) / 255);
	for (y = 0; y < 4; y++) {
		for (x = 0; x < 4; x++)
			verdict[uint2(x, y)] = colour;
	}
}
