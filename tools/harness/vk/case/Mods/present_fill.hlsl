RWStructuredBuffer<float4> Out : register(u0);

[numthreads(4, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	Out[id.x] = float4(id.x, 1, 2, 3);
}
