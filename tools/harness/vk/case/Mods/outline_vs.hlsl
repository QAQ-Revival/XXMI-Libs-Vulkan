// The vertex shader a mod gives a draw of the game for the outline of a body that is flat
// where the game's is not: it reads what its mod passes in IniParams 237 and 238 and, as
// that mod's does, draws the same parts again, with a colour of its own
Texture1D<float4> IniParams : register(t120);

struct VSIn {
	float3 position : POSITION0;
	float4 colour : COLOR0;
	uint4 indices : BLENDINDICES0;
};

struct VSOut {
	float4 position : SV_Position;
	float4 colour : COLOR0;
};

VSOut main(VSIn input)
{
	VSOut output;
	float strength = IniParams[237].x;
	output.position = float4(input.position * (1 + strength * 0.01 * IniParams[238].x), 1);
	output.colour = float4(1, 1, 0, 1);
	return output;
}
