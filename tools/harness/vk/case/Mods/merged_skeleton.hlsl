// What the merged skeleton of the mods does for one instance of a character: it takes the
// bones of the game (t0) and the part of the game's configuration of the instance that
// says where its first bone is and what its colour is (b0, rows 4 to 7), and writes the
// bones of the merged skeleton, from bone 16 on, and a configuration whose first bone is 16
cbuffer GameInstance : register(b0) { float4 first_bone_row; float4 instance_colour; float4 rows_6_7[2]; };
StructuredBuffer<float4> game_bones : register(t0);
RWBuffer<float4> config : register(u0);
RWStructuredBuffer<float4> merged : register(u1);

[numthreads(1, 1, 1)]
void main()
{
	const uint first = 16;
	uint i;

	for (i = 0; i < 16; i++)
		config[i] = 0;
	// Row 4 of the configuration: where the bones of the instance start
	config[4] = float4(first, 0, 0, 0);

	for (i = 0; i < 4; i++)
		merged[i] = 0;
	// What the vertex of the first bone, the second and the third find: the game's first bone,
	// the colour of the configuration, and what its first row says (2) as a fraction of 4
	merged[first + 1] = float4(first_bone_row.x * 0.25, first_bone_row.x * 0.25, 0, 1);
	merged[first + 2] = game_bones[0];
	merged[first + 3] = instance_colour;
}
