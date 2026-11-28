#version 450
// A stand-in for the game's shadow-family pixel shaders: five colour outputs.
layout(set = 1, binding = 2) uniform texture2D _MainTex;
layout(set = 1, binding = 4) uniform sampler sampler_MainTex;
layout(location = 0) in vec2 vs_TEXCOORD0;
layout(location = 0) out vec4 SV_Target0;
layout(location = 1) out vec4 SV_Target1;
layout(location = 2) out vec4 SV_Target2;
layout(location = 3) out vec4 SV_Target3;
layout(location = 4) out vec4 SV_Target4;
void main()
{
	vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vs_TEXCOORD0);
	SV_Target0 = vec4(c.rgb, 0.5);
	SV_Target1 = vec4(0.25);
	SV_Target2 = vec4(0.25);
	SV_Target3 = vec4(0.25);
	SV_Target4 = vec4(0.25);
}
