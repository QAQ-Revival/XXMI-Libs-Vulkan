#version 450
// A pixel shader of the game for --modular-ps, with the bindings of shader.frag: instead of one
// sample at the middle of the texture it reads all of it, every eighth texel each way, by squares
// of 256 texels. A texture that is one colour all over comes out as that colour (times the
// vertices'); one that is not as B 255, G 0, R the squares that hold another colour than the
// middle texel's, A 0. For telling what the game's device reads of a texture of a mod as a whole.
layout(set = 1, binding = 0, std140) uniform UnityPerMaterial { vec4 _BaseColor; };
layout(set = 1, binding = 2) uniform texture2D _MainTex;
layout(set = 1, binding = 4) uniform sampler sampler_MainTex;
layout(location = 0) in vec4 vs_COLOR0;
layout(location = 0) out vec4 SV_Target0;
void main()
{
	ivec2 size = textureSize(sampler2D(_MainTex, sampler_MainTex), 0);
	vec4 colour = texelFetch(sampler2D(_MainTex, sampler_MainTex), size / 2, 0);
	int squares = 0;

	for (int top = 0; top < size.y; top += 256) {
		for (int left = 0; left < size.x; left += 256) {
			bool other = false;
			for (int y = top; y < min(top + 256, size.y); y += 8) {
				for (int x = left; x < min(left + 256, size.x); x += 8)
					other = other || texelFetch(sampler2D(_MainTex, sampler_MainTex), ivec2(x, y), 0) != colour;
			}
			squares += int(other);
		}
	}
	SV_Target0 = squares == 0 ? vs_COLOR0 * colour : vec4(min(squares, 255) / 255.0, 0.0, 1.0, 0.0);
}
