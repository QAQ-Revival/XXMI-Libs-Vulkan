#version 450
// A stand-in for a Main pixel shader of the game that fades by discarding: main_v2 with the
// discard by the noise of the pixel's place the game's shaders have, here of every pixel. The
// test is one expression so that, as in the game's shaders, nothing is stored between the noise
// and the test.
layout(set = 1, binding = 2) uniform texture2D _MainTex;
layout(set = 1, binding = 4) uniform sampler sampler_MainTex;
layout(location = 0) in vec2 vs_TEXCOORD0;
layout(location = 0) out vec4 SV_Target0;
layout(location = 1) out vec4 SV_Target1;
void main()
{
	vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vs_TEXCOORD0.xy);
	if (min(-1.0 - fract(52.9829178 * fract(dot(floor(gl_FragCoord.xy), vec2(0.0671105608, 0.00583714992)))), 1.0 - c.a) < 0.0)
		discard;
	SV_Target0 = vec4(c.rgb, 0.5);
	SV_Target1 = vec4(0.25);
}
