// What the back buffer holds where a menu drew, for a mod that has no other way to see it: the
// pixel at IniParams 88.xy (a place over the panel and the icon) and at 88.zw (over the panel
// alone) become the colours of two triangles the game's draw is replaced by on the next frame
RWStructuredBuffer<float4> colours : register(u5);
Texture2D<float4> screen : register(t0);
Texture1D<float4> IniParams : register(t120);

[numthreads(1, 1, 1)]
void main()
{
	uint w, h;
	screen.GetDimensions(w, h);
	float4 icon = screen.Load(int3(IniParams[88].x * w, IniParams[88].y * h, 0));
	float4 panel = screen.Load(int3(IniParams[88].z * w, IniParams[88].w * h, 0));
	for (uint i = 0; i < 9; i++)
		colours[i] = i < 3 ? 0 : (i < 6 ? icon : panel);
}
