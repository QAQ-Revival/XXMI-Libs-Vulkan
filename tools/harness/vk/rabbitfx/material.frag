#version 450
// A Main pixel shader with two textures of the material, for harness --standin: the first
// sampled (binding 2) is BC5, a normal map, until a 4x4 stand-in takes its place; the one
// drawn (binding 3) is the diffuse. RabbitFX's diffuse of a mod belongs on binding 3 then
// too, which the format the stand-in's place had before tells.
layout(set = 1, binding = 2) uniform texture2D _BumpMap;
layout(set = 1, binding = 3) uniform texture2D _MainTex;
layout(set = 1, binding = 4) uniform sampler sampler_MainTex;
layout(location = 0) in vec2 vs_TEXCOORD0;
layout(location = 0) out vec4 SV_Target0;
layout(location = 1) out vec4 SV_Target1;
void main()
{
	vec4 n = texture(sampler2D(_BumpMap, sampler_MainTex), vs_TEXCOORD0.xy);
	vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vs_TEXCOORD0.xy);
	// Never so, but read
	if (n.a > 2.0)
		c = n;
	SV_Target0 = vec4(c.rgb, 0.5);
	SV_Target1 = vec4(0.25);
}
