// A skinned vertex shader with its tables where the game has them. Writes down where the card puts every vertex, by the
// table of this frame and by that of the last one.
cbuffer Object : register(b2) { float4 object[4]; } // rows, the last one is the place
cbuffer Prev : register(b3) { float4 prev[768]; }
cbuffer Now : register(b4) { float4 now[768]; }
cbuffer Where : register(b5) { uint first; }
RWByteAddressBuffer seen : register(u0);

struct Vertex
{
    float3 at : ATTRIBUTE0;
    uint4 bones : ATTRIBUTE3;
    float4 weights : ATTRIBUTE4;
    uint4 more_bones : ATTRIBUTE14;
    float4 more_weights : ATTRIBUTE15;
    uint id : SV_VertexID;
};
float3 Bend(Vertex v, uniform bool current)
{
    float3 to = 0;
    for (uint i = 0; i < 8; ++i) {
        const uint b = (i < 4 ? v.bones[i] : v.more_bones[i - 4]) * 3;
        const float w = i < 4 ? v.weights[i] : v.more_weights[i - 4];
        for (uint r = 0; r < 3; ++r) to[r] += w * dot(current ? now[b + r] : prev[b + r], float4(v.at, 1));
    }
    return to;
}
float4 vs_dance(Vertex v) : SV_Position
{
    const float3 to = Bend(v, true), was = Bend(v, false);
    seen.Store3((first + v.id) * 24, asuint(to));
    seen.Store3((first + v.id) * 24 + 12, asuint(was));
    return float4(mul(float4(to, 1), float4x4(object[0], object[1], object[2], object[3])).xyz, 1);
}
// Shaders that keep the table of this frame where the others have the last one.
float4 vs_image(Vertex v) : SV_Position
{
    const float3 to = Bend(v, false);
    seen.Store3((first + v.id) * 24, asuint(to));
    seen.Store3((first + v.id) * 24 + 12, asuint(to));
    return float4(mul(float4(to, 1), float4x4(object[0], object[1], object[2], object[3])).xyz, 1);
}
