// The texture merge of the mods, which puts the input textures one over another by the weights
// of IniParams 80 and 81 into the container: texture0 at weight 80.x, texture1 over it at 81.x
RWTexture2D<float4> output_texture : register(u5);
Texture2D<float4> texture0 : register(t40);
Texture2D<float4> texture1 : register(t41);

Texture1D<float4> IniParams : register(t120);
#define control0 IniParams[80].xyzw
#define control1 IniParams[81].xyzw

[numthreads(32, 32, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint width, height, a_width, a_height, b_width, b_height;
	output_texture.GetDimensions(width, height);
	texture0.GetDimensions(a_width, a_height);
	texture1.GetDimensions(b_width, b_height);
	if (id.x >= width || id.y >= height)
		return;
	float4 colour = texture0.Load(int3(id.xy * uint2(a_width, a_height) / uint2(width, height), 0)) * control0.x;
	float4 over = texture1.Load(int3(id.xy * uint2(b_width, b_height) / uint2(width, height), 0));
	output_texture[id.xy] = lerp(colour, over, control1.x);
}
