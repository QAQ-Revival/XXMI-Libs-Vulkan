#version 450
// A stand-in for the game's Main pixel shader family: two colour outputs, the
// material textures in descriptor set 1, the UV at location 0 (vec4 here).
layout(set = 1, binding = 2) uniform texture2D _MainTex;
layout(set = 1, binding = 4) uniform sampler sampler_MainTex;
layout(location = 0) in vec4 vs_TEXCOORD0;
layout(location = 0) out vec4 SV_Target0;
layout(location = 1) out vec4 SV_Target1;
void main()
{
	vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vs_TEXCOORD0.xy);
	SV_Target0 = vec4(c.rgb, 0.5);
	SV_Target1 = vec4(0.25);
}
