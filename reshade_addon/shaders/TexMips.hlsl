// TexMips -- the smaller levels of a block-compressed texture that has only its largest. Every level is an average of
// that one, kept as light in a buffer between the passes, and is encoded once. What a pass does is in `what`:
// kFirst reads the texture: the blocks of the level half its size, and the averages of the one below.
// kAverage makes the averages of a level from those of the one above, one thread a texel.
// kBlocks encodes a level from its averages. This is the one for BC7; TexMipsBc.hlsl makes that for the older formats of it.
cbuffer C : register(b0)
{
    uint what;
    uint format; // of the blocks: kBc1 ...; BC7 has a shader of its own, which does not ask
    uint srgb; // the texture is read as light; its blocks hold numbers
    uint unused;
    uint row; // the first row of blocks (of texels, for kAverage) of this dispatch, and the end of them
    uint row_end;
    uint width; // the level made, in texels
    uint height;
    uint to; // kAverage: its first texel in `light`; else its first byte in `blocks`
    uint pitch; // of a row of blocks; 0 = the level is not wanted, only what is below it
    uint from; // in `light`: kAverage reads the level above there, kBlocks its own averages
    uint from_width;
    uint from_height;
    uint below; // kFirst: the first texel in `light` of the level below
}
static const uint kFirst = 0;
static const uint kAverage = 1;
static const uint kBlocks = 2;
static const uint kBc1 = 1;
static const uint kBc3 = 2;
static const uint kBc4 = 3;
static const uint kBc5 = 4;

Texture2D<float4>   src : register(t0);
RWByteAddressBuffer blocks : register(u0);
RWByteAddressBuffer err : register(u1); // squared, 8 bytes for colour and for alpha; and the blocks that say something
RWByteAddressBuffer light : register(u2); // RGBA in half floats

groupshared uint g_rgb;
groupshared uint g_a;
groupshared uint g_detailed; // blocks that are not of one colour: a texture can be mostly empty

float SrgbOf(float c)
{
    c = saturate(c);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

float4 Light(uint at)
{
    const uint2 v = light.Load2(at * 8);
    return float4(f16tof32(v.x & 0xFFFF), f16tof32(v.x >> 16), f16tof32(v.y & 0xFFFF), f16tof32(v.y >> 16));
}

void PutLight(uint at, float4 c)
{
    const uint4 h = f32tof16(c);
    light.Store2(at * 8, uint2(h.x | h.y << 16, h.z | h.w << 16));
}

void Add64(uint off, uint v)
{
    uint prev;
    err.InterlockedAdd(off, v, prev);
    if (prev + v < prev) err.InterlockedAdd(off + 4, 1);
}

void Put(inout uint4 b, uint pos, uint bits, uint v)
{
    const uint w = pos >> 5;
    const uint o = pos & 31;
    b[w] |= v << o;
    if (o + bits > 32) b[w + 1] |= v >> (32 - o);
}

#ifndef OLDER_BLOCKS
// ---- BC7: mode 6, one line through the sixteen texels in four channels, as Bc7Half; or mode 5, where that is nearer ----

static const uint kWeight[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

void Quantize7(float4 e, out uint4 q, out uint p)
{
    q = uint4(0, 0, 0, 0);
    p = 0;
    float best = 1e30;
    [unroll] for (uint pb = 0; pb < 2; ++pb) {
        const uint4  qq = (uint4)clamp(round((e - pb) * 0.5), 0.0, 127.0);
        const float4 d = float4(qq * 2 + pb) - e;
        const float  s = dot(d, d);
        if (s < best) {
            best = s;
            q = qq;
            p = pb;
        }
    }
}

uint4 Between7(uint4 e0, uint4 e1, uint k)
{
    return ((64 - kWeight[k]) * e0 + kWeight[k] * e1 + 32) >> 6;
}

// Mode 5: a line through three of the channels and the fourth on its own, in four steps each. For blocks whose channels
// do not go together, as alpha with the colours, or the masks that share a texture. Which one is apart is the one that
// leaves the least for the other two to miss.
uint4 Apart(float4 px[16], float4 mean, float4x4 spread, out float2 wrong)
{
    const float4 each = float4(spread[0].x, spread[1].y, spread[2].z, spread[3].w);
    float4       mask = 0;
    float4       axis = 0;
    float        most = -1;
    uint         apart = 3;
    [loop] for (uint n = 0; n < 4; ++n) {
        const float4 m = float4(n != 0, n != 1, n != 2, n != 3);
        const float4 e = each * m;
        const float  top = max(max(e.x, e.y), max(e.z, e.w));
        float4       a = m * (e.x == top ? spread[0] : e.y == top ? spread[1] : e.z == top ? spread[2] : spread[3]);
        float        along = 0;
        [unroll] for (uint k = 0; k < 3; ++k) {
            const float l = dot(a, a);
            a = l > 1e-12 ? a * rsqrt(l) : 0;
            const float4 b = m * mul(spread, a);
            along = dot(a, b);
            if (k < 2) a = b;
        }
        const float score = along + dot(each, 1 - m);
        if (score > most) {
            most = score;
            mask = m;
            axis = a;
            apart = n;
        }
    }
    float2 tmin = 1e30; // of the line, and of the channel apart
    float2 tmax = -1e30;
    [unroll] for (uint i = 0; i < 16; ++i) {
        const float2 t = float2(dot(px[i] - mean, axis), dot(px[i], 1 - mask));
        tmin = min(tmin, t);
        tmax = max(tmax, t);
    }
    float4 ep0 = clamp(mean + axis * tmin.x, 0.0, 255.0) * mask;
    float4 ep1 = clamp(mean + axis * tmax.x, 0.0, 255.0) * mask;
    float  a0 = tmin.y;
    float  a1 = tmax.y;
    uint4  bits = 0;
    wrong = 1e30;
    [loop] for (uint r = 0; r < 2; ++r) {
        uint4        q0 = (uint4)round(ep0 * (127.0 / 255.0));
        uint4        q1 = (uint4)round(ep1 * (127.0 / 255.0));
        uint         o0 = (uint)round(a0);
        uint         o1 = (uint)round(a1);
        const float4 e0 = q0 << 1 | q0 >> 6;
        const float4 e1 = q1 << 1 | q1 >> 6;
        const float4 dir = e1 - e0;
        const float  dd = dot(dir, dir);
        const float  span = (float)o1 - (float)o0;
        float2       a = 0;
        float2       b = 0;
        float2       c = 0;
        float4       x0 = 0;
        float4       x1 = 0;
        float2       y = 0;
        float2       sum = 0;
        uint         ic = 0; // two bits each
        uint         ia = 0;
        [unroll] for (uint i = 0; i < 16; ++i) {
            const float  v = dot(px[i], 1 - mask);
            const float2 t = float2(dd > 0 ? dot(px[i] * mask - e0, dir) / dd : 0, span != 0 ? (v - o0) / span : 0);
            const float2 j = clamp(round(t * 3), 0, 3);
            const float2 w = (j * 21 + (j >= 2)) / 64; // 0, 21, 43, 64
            const float4 d = (round(lerp(e0, e1, w.x)) - px[i]) * mask + (round(lerp((float)o0, (float)o1, w.y)) - v) * (1 - mask);
            sum += float2(dot(d.rgb, d.rgb), d.a * d.a);
            ic |= (uint)j.x << (2 * i);
            ia |= (uint)j.y << (2 * i);
            a += (1 - w) * (1 - w);
            b += w * (1 - w);
            c += w * w;
            x0 += (1 - w.x) * px[i] * mask;
            x1 += w.x * px[i] * mask;
            y += float2(1 - w.y, w.y) * v;
        }
        if (sum.x + sum.y < wrong.x + wrong.y) {
            wrong = sum;
            if (ic & 2) { // the first index has no room for its higher bit
                const uint4 q = q0;
                q0 = q1;
                q1 = q;
                ic = ~ic;
            }
            if (ia & 2) {
                const uint o = o0;
                o0 = o1;
                o1 = o;
                ia = ~ia;
            }
            const bool3 here = uint3(0, 1, 2) == apart; // alpha stands in for the one apart
            q0.rgb = select(here, q0.aaa, q0.rgb);
            q1.rgb = select(here, q1.aaa, q1.rgb);
            ic = (ic & 1) | (ic >> 1 & ~1u); // 31 bits
            ia = (ia & 1) | (ia >> 1 & ~1u);
            bits = 0;
            Put(bits, 5, 1, 1);
            Put(bits, 6, 2, apart == 3 ? 0 : apart + 1);
            Put(bits, 8, 7, q0.r);
            Put(bits, 15, 7, q1.r);
            Put(bits, 22, 7, q0.g);
            Put(bits, 29, 7, q1.g);
            Put(bits, 36, 7, q0.b);
            Put(bits, 43, 7, q1.b);
            Put(bits, 50, 8, o0);
            Put(bits, 58, 8, o1);
            Put(bits, 66, 31, ic);
            Put(bits, 97, 31, ia);
        }
        const float2 det = a * c - b * b;
        if (abs(det.x) > 1e-6) {
            ep0 = clamp((c.x * x0 - b.x * x1) / det.x, 0.0, 255.0);
            ep1 = clamp((a.x * x1 - b.x * x0) / det.x, 0.0, 255.0);
        }
        if (abs(det.y) > 1e-6) {
            a0 = clamp((c.y * y.x - b.y * y.y) / det.y, 0.0, 255.0);
            a1 = clamp((a.y * y.y - b.y * y.x) / det.y, 0.0, 255.0);
        }
    }
    return bits;
}

uint4 Bc7(float4 px[16], out float2 wrong)
{
    float4 mean = 0;
    float4 lo = 255;
    float4 hi = 0;
    [unroll] for (uint i = 0; i < 16; ++i) {
        mean += px[i] / 16;
        lo = min(lo, px[i]);
        hi = max(hi, px[i]);
    }
    float4 c0 = 0;
    float4 c1 = 0;
    float4 c2 = 0;
    float4 c3 = 0;
    [unroll] for (uint i = 0; i < 16; ++i) {
        const float4 d = px[i] - mean;
        c0 += d.x * d;
        c1 += d.y * d;
        c2 += d.z * d;
        c3 += d.w * d;
    }
    float4 axis = hi - lo;
    [unroll] for (uint n = 0; n < 4; ++n) {
        const float4 a = float4(dot(c0, axis), dot(c1, axis), dot(c2, axis), dot(c3, axis));
        const float  l = dot(a, a);
        if (l > 1e-12) axis = a * rsqrt(l);
    }
    float tmin = 1e30;
    float tmax = -1e30;
    [unroll] for (uint i = 0; i < 16; ++i) {
        const float t = dot(px[i] - mean, axis);
        tmin = min(tmin, t);
        tmax = max(tmax, t);
    }
    float4 ep0 = clamp(mean + axis * tmin, 0.0, 255.0);
    float4 ep1 = clamp(mean + axis * tmax, 0.0, 255.0);

    uint4  bits = 0;
    float2 least = 1e30;
    [unroll] for (uint r = 0; r < 2; ++r) {
        uint4 q0;
        uint4 q1;
        uint  p0;
        uint  p1;
        uint  idx[16];
        Quantize7(ep0, q0, p0);
        Quantize7(ep1, q1, p1);
        const uint4  e0 = q0 * 2 + p0;
        const uint4  e1 = q1 * 2 + p1;
        const float4 dir = float4(e1) - float4(e0);
        const float  dd = dot(dir, dir);
        float        a = 0;
        float        b = 0;
        float        c = 0;
        float4       x0 = 0;
        float4       x1 = 0;
        float2       sum = 0;
        [unroll] for (uint i = 0; i < 16; ++i) {
            const float t = dd > 0 ? dot(px[i] - float4(e0), dir) / dd : 0;
            const int   j = clamp((int)round(t * 15.0), 0, 15);
            float4      best_d = 0;
            float       best_e = 1e30;
            for (int k = max(j - 1, 0); k <= min(j + 1, 15); ++k) {
                const float4 d = float4(Between7(e0, e1, (uint)k)) - px[i];
                const float  e = dot(d, d);
                if (e < best_e) {
                    best_e = e;
                    best_d = d;
                    idx[i] = (uint)k;
                }
            }
            sum += float2(dot(best_d.rgb, best_d.rgb), best_d.a * best_d.a);
            const float w = kWeight[idx[i]] / 64.0;
            a += (1 - w) * (1 - w);
            b += w * (1 - w);
            c += w * w;
            x0 += (1 - w) * px[i];
            x1 += w * px[i];
        }
        if (sum.x + sum.y < least.x + least.y) {
            least = sum;
            const bool turn = idx[0] >= 8; // the first index has no room for its highest bit
            bits = 0;
            Put(bits, 0, 7, 0x40);
            const uint4 s0 = turn ? q1 : q0;
            const uint4 s1 = turn ? q0 : q1;
            Put(bits, 7, 7, s0.r);
            Put(bits, 14, 7, s1.r);
            Put(bits, 21, 7, s0.g);
            Put(bits, 28, 7, s1.g);
            Put(bits, 35, 7, s0.b);
            Put(bits, 42, 7, s1.b);
            Put(bits, 49, 7, s0.a);
            Put(bits, 56, 7, s1.a);
            Put(bits, 63, 1, turn ? p1 : p0);
            Put(bits, 64, 1, turn ? p0 : p1);
            Put(bits, 65, 3, turn ? 15 - idx[0] : idx[0]);
            [unroll] for (uint i = 1; i < 16; ++i) Put(bits, 68 + (i - 1) * 4, 4, turn ? 15 - idx[i] : idx[i]);
        }
        const float det = a * c - b * b;
        if (abs(det) > 1e-6) {
            ep0 = clamp((c * x0 - b * x1) / det, 0.0, 255.0);
            ep1 = clamp((a * x1 - b * x0) / det, 0.0, 255.0);
        }
    }
    wrong = least;
    if (least.x + least.y > 8) {
        float2      other;
        const uint4 b = Apart(px, mean, float4x4(c0, c1, c2, c3), other);
        if (other.x + other.y < least.x + least.y) {
            wrong = other;
            bits = b;
        }
    }
    return bits;
}

#else
// ---- BC1's colours, and BC3's ----

uint Pack565(float3 c)
{
    const uint3 q = (uint3)round(saturate(c / 255.0) * float3(31, 63, 31));
    return q.r << 11 | q.g << 5 | q.b;
}

float3 Unpack565(uint v)
{
    const uint3 q = uint3(v >> 11, (v >> 5) & 63, v & 31);
    return float3(q.r << 3 | q.r >> 2, q.g << 2 | q.g >> 4, q.b << 3 | q.b >> 2);
}

// `holes`: texels BC1 is to leave out, which costs it one of its four colours.
uint2 Colours(float4 px[16], uint holes, out float wrong)
{
    float3 mean = 0;
    float3 lo = 255;
    float3 hi = 0;
    float  n = 0;
    [unroll] for (uint i = 0; i < 16; ++i) {
        if (holes >> i & 1) continue;
        mean += px[i].rgb;
        lo = min(lo, px[i].rgb);
        hi = max(hi, px[i].rgb);
        n += 1;
    }
    wrong = 0;
    if (n == 0) return uint2(0, 0xFFFFFFFF);
    mean /= n;
    float3 c0 = 0;
    float3 c1 = 0;
    float3 c2 = 0;
    [unroll] for (uint i = 0; i < 16; ++i) {
        if (holes >> i & 1) continue;
        const float3 d = px[i].rgb - mean;
        c0 += d.x * d;
        c1 += d.y * d;
        c2 += d.z * d;
    }
    float3 axis = hi - lo;
    [unroll] for (uint k = 0; k < 4; ++k) {
        const float3 a = float3(dot(c0, axis), dot(c1, axis), dot(c2, axis));
        const float  l = dot(a, a);
        if (l > 1e-12) axis = a * rsqrt(l);
    }
    float tmin = 1e30;
    float tmax = -1e30;
    [unroll] for (uint i = 0; i < 16; ++i) {
        if (holes >> i & 1) continue;
        const float t = dot(px[i].rgb - mean, axis);
        tmin = min(tmin, t);
        tmax = max(tmax, t);
    }
    float3 ep0 = mean + axis * tmax;
    float3 ep1 = mean + axis * tmin;
    const bool three = holes != 0;

    uint2 bits = 0;
    wrong = 1e30;
    [loop] for (uint r = 0; r < 3; ++r) {
        uint e0 = Pack565(ep0);
        uint e1 = Pack565(ep1);
        if (three ? e0 > e1 : e0 < e1) { // the order says how many colours there are
            const uint t = e0;
            e0 = e1;
            e1 = t;
        }
        const float3 p0 = Unpack565(e0);
        const float3 p1 = Unpack565(e1);
        const float  w2 = three ? 1.0 / 2 : 1.0 / 3;
        const float3 p2 = lerp(p0, p1, w2);
        const float3 p3 = lerp(p0, p1, 2.0 / 3);
        const bool   one = e0 == e1; // three colours to the decoder, and the fourth is a hole
        uint         idx = 0;
        float        sum = 0;
        float        a = 0;
        float        b = 0;
        float        c = 0;
        float3       x0 = 0;
        float3       x1 = 0;
        [unroll] for (uint i = 0; i < 16; ++i) {
            if (holes >> i & 1) {
                idx |= 3u << (2 * i);
                continue;
            }
            const float3 at = px[i].rgb;
            uint         k = 0;
            float        w = 0;
            float        e = dot(at - p0, at - p0);
            const float  d1 = dot(at - p1, at - p1);
            const float  d2 = dot(at - p2, at - p2);
            const float  d3 = dot(at - p3, at - p3);
            if (d1 < e) {
                e = d1;
                k = 1;
                w = 1;
            }
            if (d2 < e) {
                e = d2;
                k = 2;
                w = w2;
            }
            if (!three && !one && d3 < e) {
                e = d3;
                k = 3;
                w = 2.0 / 3;
            }
            idx |= k << (2 * i);
            sum += e;
            a += (1 - w) * (1 - w);
            b += w * (1 - w);
            c += w * w;
            x0 += (1 - w) * at;
            x1 += w * at;
        }
        if (sum < wrong) {
            wrong = sum;
            bits = uint2(e0 | e1 << 16, idx);
        }
        const float det = a * c - b * b;
        if (abs(det) > 1e-6) {
            ep0 = (c * x0 - b * x1) / det;
            ep1 = (a * x1 - b * x0) / det;
        }
    }
    return bits;
}

// ---- one channel, as BC3 keeps alpha and BC5 each of its two ----

uint2 Channel(float v[16], out float wrong)
{
    float lo = 255;
    float hi = 0;
    [unroll] for (uint i = 0; i < 16; ++i) {
        lo = min(lo, v[i]);
        hi = max(hi, v[i]);
    }
    const uint  e0 = (uint)round(hi);
    const uint  e1 = (uint)round(lo);
    const float span = (float)e0 - (float)e1;
    uint4       bits = uint4(e0 | e1 << 8, 0, 0, 0);
    wrong = 0;
    [unroll] for (uint i = 0; i < 16; ++i) {
        const uint t = span > 0 ? (uint)clamp(round(((float)e0 - v[i]) * 7 / span), 0, 7) : 0;
        Put(bits, 16 + 3 * i, 3, t == 0 ? 0 : t == 7 ? 1 : t + 1);
        const float d = (float)e0 - span * t / 7 - v[i];
        wrong += d * d;
    }
    return bits.xy;
}
#endif

float4 Average(uint2 id)
{
    // The texels above that this one covers: two each way, three with weights where the size above is odd.
    const uint2 above = uint2(from_width, from_height);
    const uint2 made = uint2(width, height);
    const uint2 n = select(above == made, 1, 2 + (above & 1));
    float4      sum = 0;
    for (uint y = 0; y < n.y; ++y) {
        const float wy = n.y == 1 ? 1 : n.y == 2 ? 0.5
            : (y == 0 ? (float)(made.y - id.y) : y == 1 ? (float)made.y : (float)(id.y + 1)) / above.y;
        for (uint x = 0; x < n.x; ++x) {
            const float wx = n.x == 1 ? 1 : n.x == 2 ? 0.5
                : (x == 0 ? (float)(made.x - id.x) : x == 1 ? (float)made.x : (float)(id.x + 1)) / above.x;
            const uint2 p = select(n == 1, id, id * 2) + uint2(x, y);
            sum += wx * wy * Light(from + p.y * above.x + p.x);
        }
    }
    return sum;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    const uint2 at = uint2(id.x, id.y + row);
    if (gi == 0) g_rgb = g_a = g_detailed = 0;
    GroupMemoryBarrierWithGroupSync();
    if (what == kAverage) {
        if (at.x < width && at.y < row_end) PutLight(to + at.y * width + at.x, Average(at));
    } else if (at.x < (width + 3) / 4 && at.y < row_end) {
        float4      px[16];
        const uint2 size = uint2(width, height);
        [unroll] for (uint i = 0; i < 16; ++i) { // a block over the edge repeats the last texels
            const uint2 p = min(at * 4 + uint2(i & 3, i >> 2), size - 1);
            if (what == kFirst)
                px[i] = (src.Load(int3(p * 2, 0)) + src.Load(int3(p * 2 + uint2(1, 0), 0)) +
                            src.Load(int3(p * 2 + uint2(0, 1), 0)) + src.Load(int3(p * 2 + uint2(1, 1), 0))) *
                    0.25;
            else
                px[i] = Light(from + p.y * width + p.x);
        }
        if (what == kFirst)
            [unroll] for (uint i = 0; i < 4; ++i) {
                const uint2 p = at * 2 + uint2(i & 1, i >> 1);
                const uint  k = (i & 1) * 2 + (i >> 1) * 8;
                if (all(p < size / 2))
                    PutLight(below + p.y * (width / 2) + p.x, (px[k] + px[k + 1] + px[k + 4] + px[k + 5]) * 0.25);
            }
        if (pitch) {
            float4 low = 255;
            float4 high = 0;
            [unroll] for (uint i = 0; i < 16; ++i) {
                if (srgb) px[i].rgb = float3(SrgbOf(px[i].r), SrgbOf(px[i].g), SrgbOf(px[i].b));
                px[i] = round(saturate(px[i]) * 255.0);
                low = min(low, px[i]);
                high = max(high, px[i]);
            }
            const uint to_at = to + at.y * pitch;
            float2     wrong = 0;
#ifndef OLDER_BLOCKS
            blocks.Store4(to_at + at.x * 16, Bc7(px, wrong));
#else
            const uint each = format == kBc1 || format == kBc4 ? 8 : 16;
            if (format != kBc1) // BC5's second half is its green, where BC3 has colours
                [loop] for (uint n = 0; n < (format == kBc5 ? 2 : 1); ++n) {
                    float v[16];
                    float one;
                    [unroll] for (uint i = 0; i < 16; ++i) v[i] = format == kBc3 ? px[i].a : n ? px[i].g : px[i].r;
                    blocks.Store2(to_at + at.x * each + n * 8, Channel(v, one));
                    wrong += format == kBc3 ? float2(0, one) : float2(one, 0);
                }
            if (format == kBc1 || format == kBc3) {
                uint  holes = 0;
                float one;
                if (format == kBc1)
                    [unroll] for (uint i = 0; i < 16; ++i) holes |= (px[i].a < 128 ? 1u : 0u) << i;
                blocks.Store2(to_at + at.x * each + each - 8, Colours(px, holes, one));
                wrong.x += one;
            }
#endif
            InterlockedAdd(g_rgb, (uint)wrong.x);
            InterlockedAdd(g_a, (uint)wrong.y);
            InterlockedAdd(g_detailed, any(high - low > 2) || wrong.x + wrong.y > 64 ? 1 : 0);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && what != kAverage && pitch) {
        Add64(0, g_rgb);
        Add64(8, g_a);
        Add64(16, g_detailed);
    }
}
