#version 450
// The vertex shader of --modular for test_modular_cbsize (--modular-vs), which tells what
// vs->cb_size(N) answers: the vectors of four the code reads up to, which is not the size of the
// block, and none for a block it reads nothing of. The blocks are numbered in the order they are
// first used, the one nothing reads last:
//   cb0  UnityPerDraw: 8 vectors of which the code reads up to tint[2]: 7
//   cb1  UnityInstancing: 256 instances of 16 vectors (4096), indexed by the instance, of which
//        the code reads the first 11 vectors: up to the last instance as D3D11 declares it,
//        255 * 16 + 11 = 4091, dynamically indexed
//   cb2  Material: 3328 bytes (208 vectors), of which the code reads the first and the 20th: 20
//   cb3  Unread: declared and never read: none
struct Instance { vec4 rows[16]; };
layout(set = 0, binding = 1, std140) uniform UnityPerDraw { mat4 unity_ObjectToWorld; vec4 tint[4]; };
layout(set = 2, binding = 0, std140) uniform UnityInstancing { Instance instances[256]; };
layout(set = 2, binding = 1, std140) uniform Material { vec4 head[20]; vec4 rest[188]; };
layout(set = 0, binding = 3, std140) uniform Unread { vec4 unread[8]; };
layout(location = 0) in vec3 in_POSITION0;
layout(location = 1) in vec4 in_COLOR0;
layout(location = 2) in uvec4 in_BLENDINDICES0;
layout(location = 0) out vec4 vs_COLOR0;
void main()
{
	vec4 tinted = in_COLOR0 * tint[2];
	vec4 placed = instances[gl_InstanceIndex].rows[0] + instances[gl_InstanceIndex].rows[10];
	vec4 material = head[0] + head[19];
	// What the blocks hold there is nothing: the colour of the vertex is its own
	gl_Position = vec4(in_POSITION0, 1.0) + (placed + material) * 0.0;
	vs_COLOR0 = tinted;
}
