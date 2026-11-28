// What the height and head adjustments of the modular mods do to a native part of the game's
// mesh (HeightHeadMorph.hlsl): Vertices is cs-u5 = copy vb0, a position and a word a vertex,
// and the positions are moved, here scaled in x and y by 1 + IniParams[89].z
struct Vertex { float3 position; uint frame; };
RWStructuredBuffer<Vertex> Vertices : register(u5);
Texture1D<float4> IniParams : register(t120);

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint count, stride;
    Vertices.GetDimensions(count, stride);
    if (id.x >= count) return;
    float3 p = Vertices[id.x].position;
    Vertices[id.x].position = float3(p.xy * (1 + IniParams[89].z), p.z);
}
