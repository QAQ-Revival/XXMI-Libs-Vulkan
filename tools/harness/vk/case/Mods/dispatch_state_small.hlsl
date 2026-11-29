// A dispatch that writes one texel of a strip, both by IniParams: 60.x is the texel, 61.x what
// goes in it. Run thousands of times in a list with other values each time, every dispatch has
// to have read its own.
RWTexture2D<float> strip : register(u4);

Texture1D<float4> IniParams : register(t120);

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	strip[uint2((uint)IniParams[60].x, 0)] = IniParams[61].x;
}
