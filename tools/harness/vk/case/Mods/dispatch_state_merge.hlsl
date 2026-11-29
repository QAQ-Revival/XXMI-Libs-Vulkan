// The texture merge of the mods as synth_merge.hlsl has it, in the shape the mods have theirs and
// made slow. Ten layers (t40 to t49), each with a mask (t50 to t59) and a weight (IniParams 80 to
// 89, x), are put one over the other where they have anything, into the container (u5), and a
// darker copy of that goes to a second texture (u6), which the mods leave unbound for most of
// what they put together, as they do most of the layers and all of the masks. Before a texel is
// put together, the first two layers and their weights are read IniParams[79].x times over, at
// other texels each time, so that one dispatch over a texture of 4096x2048 keeps the GPU busy for
// tens of milliseconds. What is written is made of what is read last.
RWTexture2D<float4> output_texture : register(u5);
RWTexture2D<float4> outline_texture : register(u6);
Texture2D<float4> texture0 : register(t40);
Texture2D<float4> texture1 : register(t41);
Texture2D<float4> texture2 : register(t42);
Texture2D<float4> texture3 : register(t43);
Texture2D<float4> texture4 : register(t44);
Texture2D<float4> texture5 : register(t45);
Texture2D<float4> texture6 : register(t46);
Texture2D<float4> texture7 : register(t47);
Texture2D<float4> texture8 : register(t48);
Texture2D<float4> texture9 : register(t49);
Texture2D<float4> mask0 : register(t50);
Texture2D<float4> mask1 : register(t51);
Texture2D<float4> mask2 : register(t52);
Texture2D<float4> mask3 : register(t53);
Texture2D<float4> mask4 : register(t54);
Texture2D<float4> mask5 : register(t55);
Texture2D<float4> mask6 : register(t56);
Texture2D<float4> mask7 : register(t57);
Texture2D<float4> mask8 : register(t58);
Texture2D<float4> mask9 : register(t59);

Texture1D<float4> IniParams : register(t120);

float4 over(float4 colour, Texture2D<float4> layer, Texture2D<float4> mask, uint weight, int3 at)
{
	float4 texel = layer.Load(at);
	if (any(texel))
		colour = lerp(colour, texel, (1 - mask.Load(at).w) * IniParams[weight].x);
	return colour;
}

[numthreads(32, 32, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint spin = (uint)IniParams[79].x;
	float4 seen = 0;
	for (uint n = 0; n < spin; n++) {
		int2 at = (id.xy + int2(n * 37, n * 101)) & int2(4095, 2047);
		seen += texture0.Load(int3(at, 0)) + texture1.Load(int3(at, 0)) + IniParams[80 + (n & 1)];
	}

	int3 at = int3(id.xy, 0);
	float4 colour = 0;
	colour = over(colour, texture0, mask0, 80, at);
	colour = over(colour, texture1, mask1, 81, at);
	colour = over(colour, texture2, mask2, 82, at);
	colour = over(colour, texture3, mask3, 83, at);
	colour = over(colour, texture4, mask4, 84, at);
	colour = over(colour, texture5, mask5, 85, at);
	colour = over(colour, texture6, mask6, 86, at);
	colour = over(colour, texture7, mask7, 87, at);
	colour = over(colour, texture8, mask8, 88, at);
	colour = over(colour, texture9, mask9, 89, at);
	// Never: nothing that was read is below zero, which only the GPU knows
	if (seen.x < 0)
		colour = seen;
	output_texture[id.xy] = colour;
	outline_texture[id.xy] = colour * float4(0.5, 0.5, 0.5, 1);
}
