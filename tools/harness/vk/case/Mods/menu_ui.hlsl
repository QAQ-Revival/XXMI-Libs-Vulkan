// Modular menu UI shader. Same quad convention as the old draw_2d, with box filtering so art stays clean at any scale.
Texture1D<float4> IniParams : register(t120);

#define SIZE IniParams[87].xy
#define OFFSET IniParams[87].zw

struct vs2ps {
    float4 pos : SV_Position0;
    float2 uv : TEXCOORD1;
};

#ifdef VERTEX_SHADER
void main(out vs2ps output, uint vertex : SV_VertexID)
{
    float2 o = float2(OFFSET.x*2-1, (1-OFFSET.y)*2-1);
    float2 b = float2(2*SIZE.x, -2*SIZE.y);
    switch(vertex) {
        case 0: output.pos.xy = float2(b.x+o.x, b.y+o.y); output.uv = float2(1,0); break;
        case 1: output.pos.xy = float2(b.x+o.x, o.y);     output.uv = float2(1,1); break;
        case 2: output.pos.xy = float2(o.x, b.y+o.y);     output.uv = float2(0,0); break;
        case 3: output.pos.xy = float2(o.x, o.y);         output.uv = float2(0,1); break;
        default: output.pos.xy = 0; output.uv = 0; break;
    }
    output.pos.zw = float2(0, 1);
}
#endif

#ifdef PIXEL_SHADER
Texture2D<float4> tex : register(t100);

float4 fetch(float2 p, uint w, uint h)
{
    return tex.Load(int3(clamp(int(p.x), 0, int(w)-1), clamp(int(p.y), 0, int(h)-1), 0));
}

void main(vs2ps input, out float4 result : SV_Target0)
{
    uint w, h;
    tex.GetDimensions(w, h);
    if (!w || !h) discard;
    float2 uv = float2(input.uv.x, 1 - input.uv.y);
    float2 p = uv * float2(w, h);
    float2 fp = max(fwidth(p), 0.5) * 0.25;
    float4 sum = 0;
    sum += fetch(p + float2(-fp.x, -fp.y), w, h);
    sum += fetch(p + float2( fp.x, -fp.y), w, h);
    sum += fetch(p + float2(-fp.x,  fp.y), w, h);
    sum += fetch(p + float2( fp.x,  fp.y), w, h);
    result = sum * 0.25;
}
#endif
