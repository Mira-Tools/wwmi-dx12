// VideoMips -- a level of a video's picture from the one above it, both as rows of BGRA in one buffer (video with
// mips = 0). A texture in an sRGB format cannot be written from here, so the levels are copied into it afterwards.
cbuffer C : register(b0)
{
    uint from_at;
    uint from_pitch;
    uint2 from_size;
    uint to_at;
    uint to_pitch;
    uint2 to_size;
    uint srgb; // average the light, not the numbers
}
RWByteAddressBuffer levels : register(u0);

float4 Texel(uint2 at)
{
    at = min(at, from_size - 1);
    const uint v = levels.Load(from_at + at.y * from_pitch + at.x * 4);
    float4 c = float4(v & 255, (v >> 8) & 255, (v >> 16) & 255, v >> 24) / 255;
    if (srgb) c.rgb = select(c.rgb <= 0.04045, c.rgb / 12.92, pow((c.rgb + 0.055) / 1.055, 2.4));
    return c;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= to_size)) return;
    const uint2 at = id.xy * 2;
    float4 c = (Texel(at) + Texel(at + uint2(1, 0)) + Texel(at + uint2(0, 1)) + Texel(at + uint2(1, 1))) / 4;
    if (srgb) c.rgb = select(c.rgb <= 0.0031308, c.rgb * 12.92, 1.055 * pow(c.rgb, 1 / 2.4) - 0.055);
    const uint4 b = (uint4)round(saturate(c) * 255);
    levels.Store(to_at + id.y * to_pitch + id.x * 4, b.x | b.y << 8 | b.z << 16 | b.w << 24);
}
