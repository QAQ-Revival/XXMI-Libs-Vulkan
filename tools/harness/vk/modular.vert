#version 450
// The vertex shader of a character as the modular mods find it, for --modular:
// the constants of the draw (block 0), the bones in a storage buffer (t0), the
// configuration of the instance in a block of 4096 rows (block 1) and the
// vertices in three streams. The first bone of the instance is row 4 of its
// configuration, where the bones of the instance start; the bone of a vertex is
// the one after that, plus the high byte of the first index of the vertex.
layout(set = 0, binding = 1, std140) uniform UnityPerDraw { mat4 unity_ObjectToWorld; vec4 tint[4]; };
layout(set = 0, binding = 2, std430) readonly buffer Bones { vec4 bones[]; };
layout(set = 2, binding = 0, std140) uniform UnityInstancing { vec4 instance_rows[4096]; };
layout(location = 0) in vec3 in_POSITION0;
layout(location = 1) in vec4 in_COLOR0;
layout(location = 2) in uvec4 in_BLENDINDICES0;
layout(location = 0) out vec4 vs_COLOR0;
void main()
{
	// In the order the blocks are to be numbered in: that of their first use
	vec4 tinted = in_COLOR0 * tint[2];
	// The rows are indexed by the instance, as the game does, so that the shader reads the whole
	// block as far as vs->cb_size(1) tells (4096)
	int row = gl_InstanceIndex * 16;
	uint first_bone = uint(instance_rows[row + 4].x);
	vec4 bone = bones[first_bone + 1 + (in_BLENDINDICES0.x >> 8)];
	gl_Position = vec4(in_POSITION0 + instance_rows[row + 3].xyz, 1.0);
	vs_COLOR0 = tinted + bone;
}
