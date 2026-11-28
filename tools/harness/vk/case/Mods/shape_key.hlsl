// A shape key as the mods apply it: the shader of SliderImpact's ShapeKey.hlsl, which the
// modular mods use for their bodies. rw_buffer starts as the base shape and gets the
// difference to the shape of the key, as much of it as IniParams[88].x says
struct VertexAttributes {
    float3 position;
    float normal;
};

RWStructuredBuffer<VertexAttributes> rw_buffer : register(u5);
StructuredBuffer<VertexAttributes> base : register(t50);
StructuredBuffer<VertexAttributes> shapekey : register(t51);

Texture1D<float4> IniParams : register(t120);
#define key IniParams[88].x

[numthreads(64, 1, 1)]
void main(uint3 threadID : SV_DispatchThreadID)
{
    uint i = threadID.x;
    uint count, stride;
    rw_buffer.GetDimensions(count, stride);
    if (i >= count) return;
    VertexAttributes diff;
    diff.position = shapekey[i].position - base[i].position ;
    rw_buffer[i].position += diff.position*key;
}
