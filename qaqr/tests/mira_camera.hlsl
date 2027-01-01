// The made-up game of mira_camera.cpp: constants of the sizes and at the registers that its draws bind.
cbuffer Object : register(b0) { float4 object[45]; }
cbuffer View : register(b1) { float4 view[512]; }
cbuffer Shadow : register(b2) { float4 shadow[16]; }
cbuffer Material : register(b3) { float4 material[40]; }
RWByteAddressBuffer seen : register(u0);

float4 vs(uint id : SV_VertexID) : SV_Position
{
    return object[id % 45] + view[id % 512];
}
// The base pass: a material beside the View.
float4 ps_base() : SV_Target
{
    return material[view[3].x > 0 ? 1 : 2];
}
// A pass that finds its way from the screen to a shadow map.
float4 ps_shadow(float4 at : SV_Position) : SV_Target
{
    return mul(float4(at.xyz, 1), float4x4(shadow[0], shadow[1], shadow[2], shadow[3])) + view[at.x] + shadow[4 + (uint)at.y % 12];
}
// Bone tables where the game has them, each told by its first row.
cbuffer Bones : register(b4) { float4 bones[768]; }
struct Bent
{
    float4 at : SV_Position;
    nointerpolation float2 tables : TABLES;
};
Bent vs_bones()
{
    Bent v;
    v.at = float4(0, 0, 0, 1);
    v.tables = float2(material[0].x, bones[0].x);
    return v;
}
float4 ps_bones(Bent v) : SV_Target
{
    return v.tables.xyxy;
}
// What the card reads of both.
[numthreads(64, 1, 1)] void cs(uint id : SV_DispatchThreadID)
{
    if (id < 512) seen.Store4(id * 16, asuint(view[id]));
    else if (id < 528) seen.Store4(id * 16, asuint(shadow[id - 512]));
}
