// frame_bench.cpp -- a stand-in for the game, to time the add-on and compare its pictures without the game.
//
// A D3D12 renderer with the binding pattern of a UE4 title (root CBVs, one descriptor table copied per draw, pooled
// vertex streams, recording on several threads), run under a real ReShade with the add-on loaded, on WARP. Characters
// and their mods are made up here: the mods are written into the staged WWMI folder before the device is created.
// Every frame waits for the GPU before it is recorded, so the recording times are not disturbed by WARP's own threads.
// frame_bench.ps1 stages and runs it. Results are one JSON object per run on stdout.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dxcapi.h>
#include <dbghelp.h>
#include <winternl.h>
#include <psapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

#define CHECK(x) \
    do { \
        const HRESULT hr_ = (x); \
        if (FAILED(hr_)) Die(#x, hr_, __LINE__); \
    } while (0)
#define REQUIRE(x) \
    do { \
        if (!(x)) Die(#x, 0, __LINE__); \
    } while (0)

[[noreturn]] static void Die(const char* what, HRESULT hr, int line)
{
    fprintf(stderr, "frame_bench: line %d: %s (%08lX)\n", line, what, (unsigned long)hr);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 3);
    abort();
}

// ---------------------------------------------------------------------------------------------- options

struct Options {
    fs::path wwmi; // the staged WWMI folder; empty = no mods are written
    fs::path data; // <exe>\wwmi_dx12
    int warm = 300;
    int frames = 300;
    int threads = 4; // scene recorders
    int draws = 2400; // scene draws a frame, over all recorders
    int dispatches = 200;
    int characters = 3;
    int modded = 3; // the first of them have a mod
    int char_threads = 1; // that record the characters' passes, each pass in a list of its own if there is more than one
    int idle_mods = 40; // mods of characters that are never drawn, listed before the others
    int idle_kb = 0; // a further buffer file in each of those mods, as shape keys are
    int churn = 24; // buffers and views made and destroyed a frame
    bool gpu = false;
    bool morphs = false; // the characters' shape keys, through the game's two compute shaders
    std::string image; // the last frame's character target as a .bmp
    std::string sample; // where the sampling profile goes; empty = none
    bool sample_loads = false; // of the presents from the first frame on, where the scripts are loaded, and nothing else
    std::string memory; // where the add-on's memory goes, by who took it; empty = not counted
    fs::path map; // the add-on's .map, for the profile and the memory
    int hide_from = -1; // from this frame on only the first character is drawn
    int show_from = -1; // ... and from this one all of them again
    int mod_kb = 0; // as idle_kb, in the mods of the characters
    int clock_rate = 1; // the add-on's GetTickCount64 runs this many times faster
    bool skin_mod = false; // the last character gets a mod of textures alone
    int mod_texture = 512; // the side of the mods' textures
    bool twins = false; // every second texture of a mod is a copy of the one before
    std::wstring mod_levels; // the files of the mods' textures, in sRGB: "one" level, or "averaged" ones in RGBA
    float zoom = 1.6f; // of the characters; at 24 the one in the middle fills the picture with two parts of its front
    bool fade = false; // the characters are so near the camera that they dissolve
    std::vector<std::pair<int, std::vector<int>>> keys; // frame -> virtual keys held for four frames from it
    int rt_at = -1; // an acceleration structure is built in this frame, as with ray tracing on
    std::string back_image; // the back buffer of the last frame as it was presented
    std::string outfits; // every modded character has a second mod then, and "Bench" or "Other" are off from the start
    std::vector<int> switches; // from these frames on a tool puts the ones in the place of the others, and back
    bool alone = false; // ... or there are no others, and the ones go and come
    bool hashes = false; // of the characters' target after every frame
    std::vector<std::pair<int, std::string>> asks; // in these frames a tool asks the engine this. The answers go with the rest
};
static Options g_opt;
static void (*g_on_device)(ID3D12Device*) = nullptr; // right after it was made

// ---------------------------------------------------------------------------------------------- small helpers

static double NowNs()
{
    static const double k = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e9 / (double)f.QuadPart;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * k;
}

// What this thread has run for, in ns: another program taking the core does not count, nor does waiting for a lock.
static double ThreadNs()
{
    static const double k = [] { // the cycle count's own rate, against the clock
        ULONG64 c0 = 0;
        ULONG64 c1 = 0;
        double best = 1e30;
        for (int i = 0; i < 40; ++i) {
            QueryThreadCycleTime(GetCurrentThread(), &c0);
            const double t0 = NowNs();
            while (NowNs() - t0 < 2e5) {}
            const double t1 = NowNs();
            QueryThreadCycleTime(GetCurrentThread(), &c1);
            best = (std::min)(best, (t1 - t0) / (double)(c1 - c0));
        }
        return best;
    }();
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return (double)c * k;
}

struct Rng {
    uint64_t s;
    uint32_t operator()()
    {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return (uint32_t)(s >> 33);
    }
};

static uint32_t Crc32c(uint32_t crc, const void* data, size_t n)
{
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t c = (uint32_t)~crc;
    for (; n >= 8; n -= 8, p += 8) c = _mm_crc32_u64(c, *reinterpret_cast<const uint64_t*>(p));
    for (; n; --n, ++p) c = _mm_crc32_u8((uint32_t)c, *p);
    return ~(uint32_t)c;
}

static uint64_t Fnv1a64(const void* data, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static uint64_t Align(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

template <class T> static void WriteFile(const fs::path& p, const std::vector<T>& v)
{
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(v.data()), (std::streamsize)(v.size() * sizeof(T)));
    REQUIRE(f.good());
}

// ---------------------------------------------------------------------------------------------- shaders

static std::vector<uint8_t> Compile(const std::string& src, const wchar_t* profile, const std::vector<std::wstring>& defs = {})
{
    static ComPtr<IDxcUtils> utils;
    static ComPtr<IDxcCompiler3> dxc;
    if (!dxc) {
        const HMODULE m = LoadLibraryW((g_opt.data / L"dxc" / L"dxcompiler.dll").c_str());
        REQUIRE(m);
        const auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(m, "DxcCreateInstance"));
        CHECK(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)));
        CHECK(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc)));
    }
    std::vector<LPCWSTR> args{ L"-E", L"main", L"-T", profile, L"-O2" };
    for (const auto& d : defs) {
        args.push_back(L"-D");
        args.push_back(d.c_str());
    }
    const DxcBuffer in{ src.data(), src.size(), DXC_CP_UTF8 };
    ComPtr<IDxcResult> res;
    CHECK(dxc->Compile(&in, args.data(), (UINT32)args.size(), nullptr, IID_PPV_ARGS(&res)));
    HRESULT status = E_FAIL;
    res->GetStatus(&status);
    if (FAILED(status)) {
        ComPtr<IDxcBlobUtf8> err;
        res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err), nullptr);
        fprintf(stderr, "%s\n", err ? err->GetStringPointer() : "?");
        Die("shader", status, __LINE__);
    }
    ComPtr<IDxcBlob> obj;
    CHECK(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr));
    const auto* p = static_cast<const uint8_t*>(obj->GetBufferPointer());
    return { p, p + obj->GetBufferSize() };
}

static const char* const kCharVs = R"(
cbuffer View : register(b0) { float4x4 ViewProj; float4 Pad[12]; };
cbuffer Pass : register(b1) { float4 PassScale; float4 PassPad[7]; };
cbuffer Prim : register(b2) { float4 WorldOffset; float4 PrimPad[31]; };
cbuffer PrevSkeleton : register(b3) { float4 Prev[768]; };
cbuffer Skeleton : register(b4) { float4 Bones[768]; };
struct In { float3 p : ATTRIBUTE0; float4 t : ATTRIBUTE1; float4 n : ATTRIBUTE2; float4 c : ATTRIBUTE3;
            float2 uv : ATTRIBUTE4; uint4 bi : ATTRIBUTE5; float4 bw : ATTRIBUTE6;
#ifdef MORPH
            float3 mp : ATTRIBUTE7;
#endif
};
struct Out { float4 p : SV_Position; float3 n : TEXCOORD0; float2 uv : TEXCOORD1; float4 c : COLOR0; float3 v : TEXCOORD2; };
float3 Skin(float4 m[768], uint b, float3 p) { return float3(dot(m[b*3], float4(p,1)), dot(m[b*3+1], float4(p,1)), dot(m[b*3+2], float4(p,1))); }
Out main(In i)
{
    float3 p0 = i.p;
#ifdef MORPH
    p0 += i.mp;
#endif
    float3 p = 0, q = 0;
    [unroll] for (uint k = 0; k < 4; ++k) {
        const uint b = i.bi[k];
        const float w = i.bw[k];
        p += w * float3(dot(Bones[b*3], float4(p0,1)), dot(Bones[b*3+1], float4(p0,1)), dot(Bones[b*3+2], float4(p0,1)));
        q += w * float3(dot(Prev[b*3], float4(p0,1)), dot(Prev[b*3+1], float4(p0,1)), dot(Prev[b*3+2], float4(p0,1)));
    }
#ifdef OUTLINE
    p += i.n.xyz * 0.01;
#endif
    Out o;
    o.p = mul(float4(p * PassScale.x + WorldOffset.xyz, 1), ViewProj);
    o.n = i.n.xyz; o.uv = i.uv; o.c = i.c; o.v = p - q;
    return o;
}
)";
static const char* const kCharPs = R"(
cbuffer View : register(b0) { float4 Light; float4 Pad[15]; };
cbuffer Material : register(b2) { float4 Tint; float4 MatPad[15]; };
Texture2D T0 : register(t0); Texture2D T1 : register(t1); Texture2D T2 : register(t2); Texture2D T3 : register(t3);
SamplerState S : register(s0);
struct In { float4 p : SV_Position; float3 n : TEXCOORD0; float2 uv : TEXCOORD1; float4 c : COLOR0; float3 v : TEXCOORD2; };
struct Out { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; };
Out main(In i)
{
    Out o;
    const float4 d = T0.Sample(S, i.uv);
#ifdef OUTLINE
    o.a = float4(d.rgb * 0.1 + T1.Sample(S, i.uv).rgb * 0.05, 1); o.b = 0; o.c = 0;
#else
    const float3 n = normalize(i.n + (T1.Sample(S, i.uv).xyz - 0.5) * 0.2);
    o.a = float4(d.rgb * Tint.rgb * (0.4 + 0.6 * saturate(dot(n, Light.xyz))) + T3.Sample(S, i.uv).rgb * 0.1, 1);
    o.b = float4(n * 0.5 + 0.5, 1);
    o.c = T2.Sample(S, i.uv) * i.c + float4(i.v, 0);
#endif
#ifdef FADE
    // What a character near the camera leaves out, or one that is hidden by the lesser of two constants.
    float opacity;
    [branch] if (MatPad[0].x >= 0.5) opacity = min(saturate((i.p.w - MatPad[1].x) * MatPad[1].y), MatPad[2].y);
    else opacity = min(MatPad[2].x, MatPad[2].y);
    clip(opacity - frac(52.9829189 * frac(dot(floor(i.p.xy), float2(0.06711056, 0.00583715)))));
#endif
    return o;
}
)";
static const char* const kSceneVs = R"(
cbuffer View : register(b0) { float4x4 ViewProj; float4 Pad[12]; };
cbuffer Prim : register(b2) { float4 WorldOffset; float4 PrimPad[31]; };
struct In { float3 p : ATTRIBUTE0; float4 t : ATTRIBUTE1; float2 uv : ATTRIBUTE2; };
struct Out { float4 p : SV_Position; float4 t : TEXCOORD0; float2 uv : TEXCOORD1; };
Out main(In i) { Out o; o.p = mul(float4(i.p * 0.02 + WorldOffset.xyz, 1), ViewProj); o.t = i.t * (1 + VARIANT * 0.01); o.uv = i.uv; return o; }
)";
static const char* const kScenePs = R"(
cbuffer View : register(b0) { float4 Light; float4 Pad[15]; };
cbuffer Material : register(b2) { float4 Tint; float4 MatPad[15]; };
Texture2D T0 : register(t0); Texture2D T1 : register(t1);
SamplerState S : register(s0);
struct In { float4 p : SV_Position; float4 t : TEXCOORD0; float2 uv : TEXCOORD1; };
float4 main(In i) : SV_Target0 { return T0.Sample(S, i.uv) * Tint + T1.Sample(S, i.uv * VARIANT) * 0.1 + i.t * 0.01; }
)";
static const char* const kUiVs = R"(
cbuffer View : register(b0) { float4 Rect; float4 Pad[15]; };
void main(uint id : SV_VertexID, out float4 p : SV_Position, out float2 uv : TEXCOORD0)
{ uv = float2(id & 1, id >> 1); p = float4(Rect.xy + uv * Rect.zw, 0, 1); }
)";
// An interface element as the engine's own (Slate) vertices make it.
static const char* const kHudVs = R"(
struct In { float4 uv : ATTRIBUTE0; float2 m : ATTRIBUTE1; float2 p : ATTRIBUTE2; float4 c : ATTRIBUTE3; };
void main(In i, out float4 p : SV_Position, out float4 c : COLOR0) { p = float4(i.p, 0, 1); c = i.c + float4(i.uv.xy, i.m) * 0.001; }
)";
static const char* const kHudPs = R"(
float4 main(float4 p : SV_Position, float4 c : COLOR0) : SV_Target0 { return c; }
)";
static const char* const kUiPs = R"(
Texture2D T0 : register(t0); SamplerState S : register(s0);
float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return T0.Sample(S, uv) * VARIANT; }
)";
static const char* const kSceneCs = R"(
cbuffer C : register(b0) { uint4 Params; };
Buffer<uint> In : register(t0); RWBuffer<uint> Out : register(u0);
[numthreads(8,1,1)] void main(uint3 id : SV_DispatchThreadID) { Out[id.x] = In[id.x] + Params.x * VARIANT; }
)";
// As the game's own: the loader sums each morph target's deltas into per-vertex fixed point, the multiplier scales them.
static const char* const kMorphCs = R"(
cbuffer C : register(b0) { uint4 cb0[66]; };
Buffer<uint> Ids : register(t0); Buffer<float> Offsets : register(t1);
RWBuffer<int> Out : register(u0); RWBuffer<int> Scale : register(u1);
#ifdef LOADER
[numthreads(32,1,1)] void main(uint3 id : SV_DispatchThreadID, uint3 g : SV_GroupID)
{ const uint k = g.y * 32 + id.x; if (k < cb0[64].x) { const uint v = Ids[k]; int old; InterlockedAdd(Out[v*6], (int)(Offsets[k*6] * asfloat(cb0[32].x) * 65536), old);
  InterlockedAdd(Out[v*6+1], (int)(Offsets[k*6+1] * asfloat(cb0[32].x) * 65536), old); InterlockedAdd(Out[v*6+2], (int)(Offsets[k*6+2] * asfloat(cb0[32].x) * 65536), old); } }
#else
[numthreads(32,1,1)] void main(uint3 id : SV_DispatchThreadID, uint3 g : SV_GroupID)
{ const uint k = g.y * 32 + id.x; if (k < cb0[64].y) { Out[k*6] = asint(Out[k*6] / 65536.0); Out[k*6+1] = asint(Out[k*6+1] / 65536.0); Out[k*6+2] = asint(Out[k*6+2] / 65536.0); Scale[k] = 1; } }
#endif
)";

// ---------------------------------------------------------------------------------------------- characters

constexpr uint32_t kComps = 6;
constexpr uint32_t kRing = 20; // vertices around
constexpr uint32_t kRows = 14; // and along one component
constexpr uint32_t kBonesPerComp = 24;
constexpr uint32_t kStreams = 5;
constexpr uint32_t kStrides[kStreams] = { 12, 8, 4, 8, 8 };
constexpr uint32_t kCharTextures = 4; // per component: diffuse, normal, mask, emissive

struct CharacterData {
    std::vector<uint8_t> streams[kStreams];
    std::vector<uint32_t> indices;
    uint32_t vertices = 0;
    uint32_t first[kComps] = {};
    uint32_t count[kComps] = {};
    uint32_t vb_hash = 0;
};

// A stack of tubes, one per component; `bulge` tells a mod's body from the game's, `merged` numbers bones over the
// whole character as a WWMI mod does.
static CharacterData BuildCharacter(uint32_t seed, float bulge, bool merged)
{
    CharacterData c;
    Rng rng{ seed * 77777ull + 5 };
    const float wobble = 0.02f * (float)(rng() % 100) / 100.0f;
    for (uint32_t comp = 0; comp < kComps; ++comp) {
        const uint32_t base = c.vertices;
        c.first[comp] = (uint32_t)c.indices.size();
        for (uint32_t y = 0; y < kRows; ++y)
            for (uint32_t x = 0; x < kRing; ++x) {
                const float a = 6.2831853f * (float)x / (float)(kRing - 1);
                const float v = ((float)comp + (float)y / (float)(kRows - 1)) / (float)kComps;
                const float r = 0.16f + bulge * std::sin(v * 19.0f) + wobble * std::sin(a * 3 + (float)seed);
                const float pos[3] = { r * std::cos(a), v - 0.5f, r * std::sin(a) };
                const auto put = [&](uint32_t s, const void* d, size_t n) {
                    const auto* b = static_cast<const uint8_t*>(d);
                    c.streams[s].insert(c.streams[s].end(), b, b + n);
                };
                put(0, pos, 12);
                const int8_t tn[8] = { (int8_t)(-127 * std::sin(a)), 0, (int8_t)(127 * std::cos(a)), 127,
                    (int8_t)(127 * std::cos(a)), 0, (int8_t)(127 * std::sin(a)), 127 };
                put(1, tn, 8);
                const uint8_t col[4] = { 255, (uint8_t)(comp * 40), 128, 255 };
                put(2, col, 4);
                const float uv[2] = { (float)x / (float)(kRing - 1), (float)y / (float)(kRows - 1) };
                put(3, uv, 8);
                const uint32_t b0 = (y * (kBonesPerComp - 1)) / kRows;
                const uint8_t off = (uint8_t)(merged ? comp * kBonesPerComp : 0);
                const uint8_t blend[8] = { (uint8_t)(off + b0), (uint8_t)(off + b0 + 1), off, off, 160, 95, 0, 0 };
                put(4, blend, 8);
                ++c.vertices;
            }
        for (uint32_t y = 0; y + 1 < kRows; ++y)
            for (uint32_t x = 0; x + 1 < kRing; ++x) {
                const uint32_t q = base + y * kRing + x;
                for (uint32_t i : { q, q + kRing, q + 1, q + 1, q + kRing, q + kRing + 1 }) c.indices.push_back(i);
            }
        c.count[comp] = (uint32_t)c.indices.size() - c.first[comp];
    }
    // Every character's index ranges differ, as real ones do: pad the first component with degenerate triangles.
    const uint32_t desc[6] = { (uint32_t)c.streams[0].size(), 0u, 0x9u, 0u, 0u, 0u };
    c.vb_hash = Crc32c(Crc32c(0, c.streams[0].data(), c.streams[0].size()), desc, sizeof desc);
    return c;
}

// Give each character its own component sizes, so that no two share a (first index, index count) range.
static void Vary(CharacterData& c, uint32_t which)
{
    std::vector<uint32_t> out;
    for (uint32_t k = 0; k < kComps; ++k) {
        const uint32_t from = c.first[k];
        c.first[k] = (uint32_t)out.size();
        out.insert(out.end(), c.indices.begin() + from, c.indices.begin() + from + c.count[k]);
        for (uint32_t t = 0; t < which * 3 + k; ++t) out.insert(out.end(), 3, c.indices[from]);
        c.count[k] = (uint32_t)out.size() - c.first[k];
    }
    c.indices.swap(out);
}

// ---------------------------------------------------------------------------------------------- textures

struct Texture {
    uint32_t size = 0;
    uint32_t mips = 0;
    std::vector<std::vector<uint8_t>> mip; // BC7 blocks, tight
    uint32_t hash = 0;
};

static void Bc7Block(uint8_t* out, const uint8_t a[4], const uint8_t b[4], uint32_t seed)
{ // mode 6: one subset, two RGBA endpoints of 7 bits and a parity bit, 4-bit indices
    uint64_t lo = 1ull << 6;
    unsigned at = 7;
    uint64_t hi = 0;
    const auto put = [&](uint64_t v, unsigned n) {
        for (unsigned i = 0; i < n; ++i, ++at)
            if ((v >> i) & 1) (at < 64 ? lo : hi) |= 1ull << (at & 63);
    };
    for (int c = 0; c < 4; ++c) {
        put(a[c] >> 1, 7);
        put(b[c] >> 1, 7);
    }
    put(1, 1);
    put(1, 1);
    for (unsigned i = 0; i < 16; ++i) put(i == 0 ? (seed & 7) : ((seed >> (i & 7)) + i) & 15, i == 0 ? 3 : 4);
    memcpy(out, &lo, 8);
    memcpy(out + 8, &hi, 8);
}

static Texture MakeTexture(uint32_t size, uint32_t seed, uint8_t r, uint8_t g, uint8_t b)
{
    Texture t;
    t.size = size;
    for (uint32_t s = size; s >= 4; s /= 2) ++t.mips;
    for (uint32_t m = 0; m < t.mips; ++m) {
        const uint32_t blocks = (std::max)(1u, (size >> m) / 4);
        std::vector<uint8_t> d((size_t)blocks * blocks * 16);
        for (uint32_t y = 0; y < blocks; ++y)
            for (uint32_t x = 0; x < blocks; ++x) {
                const uint32_t cell = ((x * 8 / blocks) ^ (y * 8 / blocks)) & 1;
                const uint8_t c0[4] = { (uint8_t)(r >> cell), (uint8_t)(g >> cell), (uint8_t)(b >> cell), 255 };
                const uint8_t c1[4] = { (uint8_t)(r / 2 + 60), (uint8_t)(g / 2 + 60), (uint8_t)(b / 2 + 60), 255 };
                Bc7Block(&d[((size_t)y * blocks + x) * 16], c0, c1, seed + (x >> 2) * 7 + (y >> 2) * 13);
            }
        t.mip.push_back(std::move(d));
    }
    const uint32_t desc[11] = { size, size, t.mips, 1, 97, 1, 0, 0, 8, 0, 0 };
    t.hash = Crc32c(Crc32c(0, t.mip[0].data(), t.mip[0].size()), desc, sizeof desc);
    return t;
}

// Its first level as the decoder has it, and every smaller one averaged from that: of the light, as sRGB is filtered.
static std::vector<std::vector<uint8_t>> AveragedLevels(const Texture& t)
{
    static constexpr int kWeight[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };
    std::vector<double> at((size_t)t.size * t.size * 4);
    for (uint32_t b = 0; b < t.mip[0].size() / 16; ++b) {
        uint64_t w[2];
        memcpy(w, &t.mip[0][b * 16], 16);
        unsigned bit = 7; // Bc7Block's mode
        const auto get = [&](unsigned n) {
            int v = 0;
            for (unsigned i = 0; i < n; ++i, ++bit) v |= (int)(w[bit >> 6] >> (bit & 63) & 1) << i;
            return v;
        };
        int e[2][4];
        for (int c = 0; c < 4; ++c)
            for (int k = 0; k < 2; ++k) e[k][c] = get(7) * 2;
        for (int k = 0; k < 2; ++k)
            for (int c = 0, one = get(1); c < 4; ++c) e[k][c] += one;
        for (uint32_t i = 0; i < 16; ++i) {
            const int k = kWeight[get(i ? 4 : 3)];
            const size_t x = b % (t.size / 4) * 4 + i % 4;
            const size_t y = b / (t.size / 4) * 4 + i / 4;
            for (int c = 0; c < 4; ++c) {
                const double v = (((64 - k) * e[0][c] + k * e[1][c] + 32) >> 6) / 255.0;
                at[(y * t.size + x) * 4 + c] = c == 3 ? v : v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
            }
        }
    }
    std::vector<std::vector<uint8_t>> out;
    for (size_t side = t.size;; side /= 2) {
        std::vector<uint8_t>& level = out.emplace_back(side * side * 4);
        for (size_t i = 0; i < level.size(); ++i) {
            const double v = at[i];
            level[i] = (uint8_t)std::lround(
                255 * (i % 4 == 3 ? v : v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - 0.055));
        }
        if (side == 1) return out;
        for (size_t y = 0; y < side / 2; ++y)
            for (size_t x = 0; x < side / 2; ++x)
                for (size_t c = 0; c < 4; ++c) {
                    const double* const from = &at[(y * 2 * side + x * 2) * 4 + c];
                    at[(y * (side / 2) + x) * 4 + c] = (from[0] + from[4] + from[side * 4] + from[side * 4 + 4]) / 4;
                }
    }
}

static void WriteDds(const fs::path& p, const Texture& t)
{
    const bool averaged = g_opt.mod_levels == L"averaged";
    const std::vector<std::vector<uint8_t>> levels = averaged ? AveragedLevels(t) : t.mip;
    const size_t n = g_opt.mod_levels == L"one" ? 1 : levels.size();
    std::vector<uint32_t> h(37);
    h[0] = 0x20534444;
    h[1] = 124;
    h[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000 | 0x20000;
    h[3] = h[4] = t.size;
    h[5] = (uint32_t)levels[0].size();
    h[7] = (uint32_t)n;
    h[19] = 32;
    h[20] = 4;
    h[21] = 0x30315844;
    h[27] = 0x401008;
    h[32] = averaged ? 29 : g_opt.mod_levels.empty() ? 98 : 99;
    h[33] = 3;
    h[35] = 1;
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(h.data()), 148);
    for (size_t i = 0; i < n; ++i) f.write(reinterpret_cast<const char*>(levels[i].data()), (std::streamsize)levels[i].size());
    REQUIRE(f.good());
}

// ---------------------------------------------------------------------------------------------- the mods

constexpr uint32_t kMorphTargets = 300; // vertices a character's shape key moves

struct ModFiles {
    CharacterData body;
    std::vector<Texture> game_textures; // the ones it replaces
};

static std::string Hex(uint64_t v, int digits)
{
    char b[24];
    snprintf(b, sizeof b, "%0*llx", digits, (unsigned long long)v);
    return b;
}

// A mod of textures alone.
static void WriteSkin(const fs::path& dir, const std::vector<uint32_t>& tex_hashes, uint32_t which)
{
    fs::create_directories(dir);
    std::ofstream f(dir / "mod.ini");
    for (size_t t = 0; t < tex_hashes.size(); ++t) {
        const std::string name = "t" + std::to_string(t) + ".dds";
        const size_t as = g_opt.twins ? t / 2 * 2 : t;
        f << "[ResourceTexture" << t << "]\nfilename = " << name << "\n[TextureOverrideTexture" << t << "]\nhash = "
          << Hex(tex_hashes[t], 8) << "\nthis = ResourceTexture" << t << "\n\n";
        WriteDds(dir / name,
            MakeTexture((uint32_t)g_opt.mod_texture, (uint32_t)(5000 + which * 100 + as), 250, (uint8_t)(as % 2 * 120), 20));
    }
    REQUIRE(f.good());
}

static void WriteMod(const fs::path& dir, const CharacterData& game, const std::vector<uint32_t>& tex_hashes, uint32_t which)
{
    fs::create_directories(dir / "Meshes");
    fs::create_directories(dir / "Textures");
    CharacterData mod = BuildCharacter(1000 + which, 0.05f, true);
    Vary(mod, 7 + which);
    static const char* const names[kStreams] = { "Position", "Vector", "Color", "TexCoord", "Blend" };
    static const char* const formats[kStreams] = { "R32G32B32_FLOAT", "R8G8B8A8_SNORM", "R8G8B8A8_UNORM", "R32G32_FLOAT",
        "R8_UINT" };
    std::ofstream f(dir / "mod.ini");
    f << "; written by frame_bench\n[Constants]\nglobal $required_wwmi_version = 0.91\nglobal $object_guid = "
      << 100000 + which << "\nglobal $mesh_vertex_count = " << mod.vertices
      << "\nglobal $mod_id = -1000\nglobal $state_id = 0\nglobal $mod_enabled = 0\nglobal $object_detected = 0\n"
         "global persist $outfit = 0\n\n[KeyOutfit]\nkey = no_modifiers VK_NUMPAD5\ntype = cycle\n$outfit = 0,1,2\n\n"
         "[ResourceModName]\ntype = Buffer\ndata = \"Bench mod\"\n[ResourceModAuthor]\n[ResourceModDesc]\n[ResourceModLink]\n"
         "[ResourceModLogo]\n\n"
         "[Present]\nif $object_detected\n    if $mod_enabled\n        post $object_detected = 0\n"
         "        run = CommandListUpdateMergedSkeleton\n    else\n        if $mod_id == -1000\n"
         "            run = CommandListRegisterMod\n        endif\n    endif\nendif\n\n"
         "[CommandListRegisterMod]\n$\\WWMIv1\\required_wwmi_version = $required_wwmi_version\n"
         "$\\WWMIv1\\object_guid = $object_guid\nResource\\WWMIv1\\ModName = ref ResourceModName\n"
         "Resource\\WWMIv1\\ModAuthor = ref ResourceModAuthor\nResource\\WWMIv1\\ModDesc = ref ResourceModDesc\n"
         "Resource\\WWMIv1\\ModLink = ref ResourceModLink\nResource\\WWMIv1\\ModLogo = ref ResourceModLogo\n"
         "run = CommandList\\WWMIv1\\RegisterMod\n$mod_id = $\\WWMIv1\\mod_id\nif $mod_id >= 0\n    $mod_enabled = 1\nendif\n\n"
         "[CommandListUpdateMergedSkeleton]\nif $state_id\n    $state_id = 0\nelse\n    $state_id = 1\nendif\n"
         "ResourceMergedSkeleton = copy ResourceMergedSkeletonRW\n"
         "ResourceExtraMergedSkeleton = copy ResourceExtraMergedSkeletonRW\n\n"
         "[ResourceMergedSkeleton]\n[ResourceMergedSkeletonRW]\ntype = RWBuffer\nformat = R32G32B32A32_FLOAT\narray = 768\n"
         "[ResourceExtraMergedSkeleton]\n[ResourceExtraMergedSkeletonRW]\ntype = RWBuffer\nformat = R32G32B32A32_FLOAT\n"
         "array = 768\n\n"
         "[CommandListMergeSkeleton]\n$\\WWMIv1\\custom_mesh_scale = 1.0\ncs-cb8 = ref vs-cb4\n"
         "cs-u6 = ResourceMergedSkeletonRW\nrun = CustomShader\\WWMIv1\\SkeletonMerger\ncs-cb8 = ref vs-cb3\n"
         "cs-u6 = ResourceExtraMergedSkeletonRW\nrun = CustomShader\\WWMIv1\\SkeletonMerger\n\n"
         "[CommandListTriggerResourceOverrides]\n";
    for (int t = 0; t < 8; ++t) f << "CheckTextureOverride = ps-t" << t << "\n";
    f << "\n[ResourceBypassVB0]\n[CommandListOverrideSharedResources]\nResourceBypassVB0 = ref vb0\n"
         "ib = ResourceIndexBuffer\nvb0 = ResourcePositionBuffer\nvb1 = ResourceVectorBuffer\nvb2 = ResourceColorBuffer\n"
         "vb3 = ResourceTexCoordBuffer\nvb4 = ResourceBlendBuffer\nvs-cb3 = ResourceExtraMergedSkeleton\n"
         "vs-cb4 = ResourceMergedSkeleton\n\n[CommandListCleanupSharedResources]\nvb0 = ref ResourceBypassVB0\n\n"
         "[ResourceIndexBuffer]\ntype = Buffer\nformat = DXGI_FORMAT_R32_UINT\nstride = 12\nfilename = Meshes/Index.buf\n\n";
    for (uint32_t s = 0; s < kStreams; ++s)
        f << "[Resource" << names[s] << "Buffer]\ntype = Buffer\nformat = DXGI_FORMAT_" << formats[s]
          << "\nstride = " << kStrides[s] << "\nfilename = Meshes/" << names[s] << ".buf\n\n";
    for (uint32_t k = 0; k < kComps; ++k) {
        f << "[TextureOverrideComponent" << k << "]\nhash = " << Hex(game.vb_hash, 8) << "\nmatch_first_index = " << game.first[k]
          << "\nmatch_index_count = " << game.count[k] << "\n$object_detected = 1\nif $mod_enabled\n    local $state_id_" << k
          << "\n    if $state_id_" << k << " != $state_id\n        $state_id_" << k
          << " = $state_id\n        $\\WWMIv1\\vg_offset = " << k * kBonesPerComp << "\n        $\\WWMIv1\\vg_count = "
          << kBonesPerComp
          << "\n        run = CommandListMergeSkeleton\n    endif\n    if ResourceMergedSkeleton !== null\n"
             "        handling = skip\n        run = CommandListTriggerResourceOverrides\n"
             "        run = CommandListOverrideSharedResources\n";
        const uint32_t half = mod.count[k] / 6 * 3; // two objects, one of them behind the toggle
        f << "        ; Draw Component " << k << " part A\n        drawindexed = " << half << ", " << mod.first[k]
          << ", 0\n        if $outfit < 2\n            ; Draw Component " << k << " part B\n            drawindexed = "
          << mod.count[k] - half << ", " << mod.first[k] + half << ", 0\n        endif\n"
          << "        run = CommandListCleanupSharedResources\n    endif\nendif\n\n";
    }
    for (size_t t = 0; t < tex_hashes.size(); ++t) {
        f << "[ResourceTexture" << t << "]\nfilename = Textures/t" << t << ".dds\n[TextureOverrideTexture" << t
          << "]\nhash = " << Hex(tex_hashes[t], 8) << "\nmatch_priority = 0\nthis = ResourceTexture" << t << "\n\n";
        const size_t as = g_opt.twins ? t / 2 * 2 : t;
        const uint8_t c = (uint8_t)(60 + (as * 37 + which * 90) % 190);
        WriteDds(dir / "Textures" / ("t" + std::to_string(t) + ".dds"),
            MakeTexture((uint32_t)g_opt.mod_texture, (uint32_t)(5000 + which * 100 + as), c, (uint8_t)(255 - c),
                (uint8_t)(which * 80)));
    }
    if (const int extra_kb = which >= 20 ? g_opt.idle_kb : g_opt.mod_kb) {
        f << "[ResourceExtraBuffer]\ntype = Buffer\nformat = DXGI_FORMAT_R32_FLOAT\nfilename = Meshes/Extra.buf\n";
        std::vector<uint32_t> extra((size_t)extra_kb * 256);
        Rng rng{ which };
        for (uint32_t& e : extra) e = rng();
        WriteFile(dir / "Meshes" / "Extra.buf", extra);
    }
    REQUIRE(f.good());
    WriteFile(dir / "Meshes" / "Index.buf", mod.indices);
    for (uint32_t s = 0; s < kStreams; ++s)
        WriteFile(dir / "Meshes" / (std::string(names[s]) + ".buf"), mod.streams[s]);
}

// ---------------------------------------------------------------------------------------------- the renderer

constexpr uint32_t kTarget = 256; // the characters' render targets
constexpr uint32_t kFramesInFlight = 1;
constexpr uint32_t kOnline = 400000; // shader-visible descriptors

struct Buffer {
    ComPtr<ID3D12Resource> res;
    uint64_t va = 0;
    uint32_t bytes = 0;
};

struct UploadRing { // one per recording thread and frame: constant buffers
    ComPtr<ID3D12Resource> res;
    uint8_t* cpu = nullptr;
    uint64_t va = 0;
    uint32_t at = 0;
    uint32_t size = 0;
    uint64_t Push(const void* data, uint32_t n, uint32_t reserve = 0)
    {
        const uint32_t take = (uint32_t)Align((std::max)(n, reserve), 256);
        if (at + take > size) at = 0;
        memcpy(cpu + at, data, n);
        const uint64_t r = va + at;
        at += take;
        return r;
    }
};

struct Recorder {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    UploadRing ring;
    uint32_t online_at = 0;
    uint32_t online_lo = 0;
    uint32_t online_hi = 0;
};

struct Character {
    CharacterData data;
    Buffer vb; // all streams, one after the other from 256-byte boundaries
    Buffer ib;
    uint64_t stream_at[kStreams] = {};
    ComPtr<ID3D12Resource> tex[kComps * kCharTextures];
    uint32_t srv[kComps * kCharTextures] = {};
    Buffer morph; // vb6: the shape keys' result
    uint32_t morph_uav = 0;
    Buffer morph_scale;
    uint32_t morph_scale_uav = 0;
};

struct SceneMesh {
    Buffer pos;
    Buffer tan;
    Buffer uv;
    Buffer ib;
    uint32_t indices = 0;
};

enum Category { kScene, kChars, kCompute, kUi, kChurn, kExecute, kPresent, kCategories };
static const char* const kCategoryNames[kCategories] = { "scene_draw", "char_draw", "dispatch", "ui_draw", "churn_op", "execute",
    "present" };

struct Renderer {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swap;
    ComPtr<ID3D12Fence> fence;
    uint64_t fence_value = 0;
    HANDLE event = nullptr;
    HWND hwnd = nullptr;
    ComPtr<ID3D12DescriptorHeap> offline;
    ComPtr<ID3D12DescriptorHeap> online;
    ComPtr<ID3D12DescriptorHeap> rtv;
    ComPtr<ID3D12DescriptorHeap> dsv;
    uint32_t inc = 0;
    uint32_t rtv_inc = 0;
    uint32_t dsv_inc = 0;
    uint32_t offline_at = 0;
    ComPtr<ID3D12RootSignature> gfx;
    ComPtr<ID3D12RootSignature> cmp;
    std::vector<ComPtr<ID3D12PipelineState>> scene_pso;
    std::vector<ComPtr<ID3D12PipelineState>> ui_pso;
    std::vector<ComPtr<ID3D12PipelineState>> cs_pso;
    ComPtr<ID3D12PipelineState> depth_pso;
    ComPtr<ID3D12PipelineState> base_pso;
    ComPtr<ID3D12PipelineState> outline_pso;
    ComPtr<ID3D12PipelineState> morph_load;
    ComPtr<ID3D12PipelineState> morph_scale;
    std::vector<Character> chars;
    std::vector<SceneMesh> meshes;
    std::vector<ComPtr<ID3D12Resource>> scene_tex;
    std::vector<uint32_t> scene_srv;
    std::vector<ComPtr<ID3D12Resource>> idle;
    Buffer cs_in;
    Buffer cs_out;
    uint32_t cs_srv = 0;
    uint32_t cs_uav = 0;
    Buffer morph_ids;
    Buffer morph_offsets;
    uint32_t morph_ids_srv = 0;
    uint32_t morph_offsets_srv = 0;
    ComPtr<ID3D12Resource> target[3];
    ComPtr<ID3D12Resource> depth;
    ComPtr<ID3D12Resource> scene_target;
    ComPtr<ID3D12Resource> stream_upload; // a texture streamed in again and again
    std::vector<Recorder> rec; // scene threads, then characters, compute, ui; the characters' passes if on threads
    ComPtr<ID3D12CommandAllocator> up_alloc;
    ComPtr<ID3D12GraphicsCommandList> up;
    std::vector<ComPtr<ID3D12Resource>> up_keep;
    std::vector<std::function<void()>> churned;

    D3D12_CPU_DESCRIPTOR_HANDLE Off(uint32_t i) const { return { offline->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)i * inc }; }

    ComPtr<ID3D12Resource> Create(D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv = nullptr)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        ComPtr<ID3D12Resource> r;
        CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, s, cv, IID_PPV_ARGS(&r)));
        return r;
    }
    static D3D12_RESOURCE_DESC BufDesc(uint64_t bytes, D3D12_RESOURCE_FLAGS fl = D3D12_RESOURCE_FLAG_NONE)
    {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = fl;
        return d;
    }
    static D3D12_RESOURCE_DESC TexDesc(uint32_t w, uint32_t h, uint32_t mips, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl = D3D12_RESOURCE_FLAG_NONE)
    {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = (UINT16)mips;
        d.Format = f;
        d.SampleDesc.Count = 1;
        d.Flags = fl;
        return d;
    }
    ComPtr<ID3D12Resource> Upload(const void* data, uint64_t bytes)
    {
        auto r = Create(D3D12_HEAP_TYPE_UPLOAD, BufDesc(bytes), D3D12_RESOURCE_STATE_GENERIC_READ);
        void* p = nullptr;
        CHECK(r->Map(0, nullptr, &p));
        memcpy(p, data, bytes);
        r->Unmap(0, nullptr);
        up_keep.push_back(r);
        return r;
    }
    Buffer MakeBuffer(const void* data, uint64_t bytes, D3D12_RESOURCE_FLAGS fl = D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATES after = D3D12_RESOURCE_STATE_GENERIC_READ)
    {
        Buffer b;
        b.res = Create(D3D12_HEAP_TYPE_DEFAULT, BufDesc(bytes, fl), D3D12_RESOURCE_STATE_COPY_DEST);
        b.va = b.res->GetGPUVirtualAddress();
        b.bytes = (uint32_t)bytes;
        if (data) up->CopyBufferRegion(b.res.Get(), 0, Upload(data, bytes).Get(), 0, bytes);
        Barrier(up.Get(), b.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, after);
        return b;
    }
    static void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
    {
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
        cl->ResourceBarrier(1, &x);
    }
    ComPtr<ID3D12Resource> MakeTex(const Texture& t)
    {
        const auto d = TexDesc(t.size, t.size, t.mips, DXGI_FORMAT_BC7_TYPELESS);
        auto r = Create(D3D12_HEAP_TYPE_DEFAULT, d, D3D12_RESOURCE_STATE_COPY_DEST);
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(t.mips);
        std::vector<UINT> rows(t.mips);
        std::vector<UINT64> row(t.mips);
        UINT64 total = 0;
        dev->GetCopyableFootprints(&d, 0, t.mips, 0, fp.data(), rows.data(), row.data(), &total);
        std::vector<uint8_t> data(total);
        for (uint32_t m = 0; m < t.mips; ++m)
            for (UINT y = 0; y < rows[m]; ++y)
                memcpy(&data[fp[m].Offset + (UINT64)y * fp[m].Footprint.RowPitch], &t.mip[m][y * row[m]], row[m]);
        const auto u = Upload(data.data(), total);
        for (uint32_t m = 0; m < t.mips; ++m) {
            fp[m].Footprint.Format = DXGI_FORMAT_BC7_UNORM;
            D3D12_TEXTURE_COPY_LOCATION dst{ r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            dst.SubresourceIndex = m;
            D3D12_TEXTURE_COPY_LOCATION src{ u.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            src.PlacedFootprint = fp[m];
            up->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        Barrier(up.Get(), r.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return r;
    }
    uint32_t TexSrv(ID3D12Resource* r)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = DXGI_FORMAT_BC7_UNORM_SRGB;
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2D.MipLevels = (UINT)-1;
        dev->CreateShaderResourceView(r, &s, Off(offline_at));
        return offline_at++;
    }
    // The characters' views made again, as a game does for textures that stream in. Those made before the mods were
    // loaded keep the game's textures; a mesh mod finds its own by the draw.
    void RenewSrvs()
    {
        const uint32_t at = offline_at;
        for (const Character& c : chars)
            for (uint32_t t = 0; t < kComps * kCharTextures; ++t) {
                offline_at = c.srv[t];
                TexSrv(c.tex[t].Get());
            }
        offline_at = at;
    }
    uint32_t BufSrv(const Buffer& b, DXGI_FORMAT f, uint32_t stride)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = f;
        s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Buffer.NumElements = b.bytes / stride;
        dev->CreateShaderResourceView(b.res.Get(), &s, Off(offline_at));
        return offline_at++;
    }
    uint32_t BufUav(const Buffer& b, DXGI_FORMAT f, uint32_t stride)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC s{};
        s.Format = f;
        s.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        s.Buffer.NumElements = b.bytes / stride;
        dev->CreateUnorderedAccessView(b.res.Get(), nullptr, &s, Off(offline_at));
        return offline_at++;
    }
    // A run of descriptors copied into the online heap one by one, as UE4 does; its GPU handle.
    D3D12_GPU_DESCRIPTOR_HANDLE Table(Recorder& r, const uint32_t* from, uint32_t n) const
    {
        if (r.online_at + n > r.online_hi) r.online_at = r.online_lo;
        const D3D12_CPU_DESCRIPTOR_HANDLE dst{ online->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)r.online_at * inc };
        D3D12_CPU_DESCRIPTOR_HANDLE src[16];
        UINT ones[16];
        for (uint32_t i = 0; i < n; ++i) {
            src[i] = Off(from[i]);
            ones[i] = 1;
        }
        const UINT count = n;
        dev->CopyDescriptors(1, &dst, &count, n, src, ones, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_GPU_DESCRIPTOR_HANDLE g{ online->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)r.online_at * inc };
        r.online_at += n;
        return g;
    }

    void Wait()
    {
        CHECK(queue->Signal(fence.Get(), ++fence_value));
        if (fence->GetCompletedValue() < fence_value) {
            CHECK(fence->SetEventOnCompletion(fence_value, event));
            if (WaitForSingleObject(event, 60000) != WAIT_OBJECT_0) Die("the GPU did not finish the frame", dev->GetDeviceRemovedReason(), __LINE__);
        }
    }

    void Init();
    void Pipelines();
    void Assets(const std::vector<CharacterData>& game, const std::vector<std::vector<Texture>>& textures);
    void Begin(Recorder& r, bool compute = false);
    void RecordScene(Recorder& r, int thread, int frame, int draws);
    // What a frame's draws of the characters share, whichever list they are in.
    struct CharFrame {
        int n = 0; // characters drawn
        uint64_t view_cb = 0;
        uint64_t light_cb = 0;
        std::vector<uint64_t> bones; // by character and component, this frame's pose and the last one's
    };
    static constexpr int kCharPasses = 5;
    CharFrame PrepareChars(Recorder& r, int frame) const;
    void BeginChars(Recorder& r, bool clear);
    int RecordCharPass(Recorder& r, const CharFrame& f, int pass); // the draws
    void RecordCompute(Recorder& r, int frame);
    void RecordUi(Recorder& r, int frame, int draws, ID3D12Resource* back, D3D12_CPU_DESCRIPTOR_HANDLE back_rtv);
    void SaveImage(const std::string& path);
    void SaveBack(const std::string& path, ID3D12Resource* back);
    void BuildAccel(ID3D12GraphicsCommandList* cl);
    ComPtr<ID3D12PipelineState> hud_pso;
    Buffer hud_vb;
    Buffer accel_in;
    ComPtr<ID3D12Resource> accel;
    ComPtr<ID3D12Resource> accel_scratch;
    uint64_t TargetHash(std::vector<uint8_t>* pixels = nullptr);
};

void Renderer::Init()
{
    CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter> adapter;
    if (!g_opt.gpu) CHECK(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    CHECK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
    if (g_on_device) g_on_device(dev.Get());
    D3D12_COMMAND_QUEUE_DESC qd{};
    CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
    CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"wwmi_frame_bench";
    RegisterClassW(&wc);
    hwnd = CreateWindowW(wc.lpszClassName, L"frame_bench", WS_POPUP | WS_VISIBLE, 0, 0, 640, 360, nullptr, nullptr, wc.hInstance, nullptr);
    REQUIRE(hwnd);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 640;
    sd.Height = 360;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> s1;
    CHECK(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &s1));
    CHECK(s1.As(&swap));

    inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    dsv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE t, UINT n, bool vis) {
        const D3D12_DESCRIPTOR_HEAP_DESC d{ t, n, vis ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        ComPtr<ID3D12DescriptorHeap> h;
        CHECK(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)));
        return h;
    };
    offline = heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16384, false);
    online = heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kOnline, true);
    rtv = heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, false);
    dsv = heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4, false);
    CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&up_alloc)));
    CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, up_alloc.Get(), nullptr, IID_PPV_ARGS(&up)));

    const uint32_t recorders = (uint32_t)g_opt.threads + 3 + (g_opt.char_threads > 1 ? kCharPasses : 0);
    rec.resize(recorders);
    for (uint32_t i = 0; i < recorders; ++i) {
        Recorder& r = rec[i];
        CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.alloc)));
        CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.alloc.Get(), nullptr, IID_PPV_ARGS(&r.cl)));
        CHECK(r.cl->Close());
        r.ring.size = 8u << 20;
        r.ring.res = Create(D3D12_HEAP_TYPE_UPLOAD, BufDesc(r.ring.size), D3D12_RESOURCE_STATE_GENERIC_READ);
        CHECK(r.ring.res->Map(0, nullptr, reinterpret_cast<void**>(&r.ring.cpu)));
        r.ring.va = r.ring.res->GetGPUVirtualAddress();
        r.online_lo = r.online_at = i * (kOnline / recorders);
        r.online_hi = r.online_lo + kOnline / recorders;
    }
}

static D3D12_ROOT_PARAMETER RootCbv(UINT reg, D3D12_SHADER_VISIBILITY v)
{
    D3D12_ROOT_PARAMETER p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p.Descriptor.ShaderRegister = reg;
    p.ShaderVisibility = v;
    return p;
}

enum GfxRoot { kRootPsTable, kRootVsB0, kRootVsB1, kRootVsB2, kRootVsB3, kRootVsB4, kRootPsB0, kRootPsB2, kRootConstants };

void Renderer::Pipelines()
{
    const auto root = [&](std::vector<D3D12_ROOT_PARAMETER> ps, bool sampler) {
        D3D12_STATIC_SAMPLER_DESC ss{};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        ss.MaxLOD = 100;
        const D3D12_ROOT_SIGNATURE_DESC d{ (UINT)ps.size(), ps.data(), sampler ? 1u : 0u, &ss,
            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
        ComPtr<ID3DBlob> b, e;
        CHECK(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e));
        ComPtr<ID3D12RootSignature> r;
        CHECK(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&r)));
        return r;
    };
    const D3D12_DESCRIPTOR_RANGE srvs{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 8, 0, 0, 0 };
    D3D12_ROOT_PARAMETER table{};
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = { 1, &srvs };
    table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_PARAMETER constants{};
    constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.Constants = { 7, 0, 4 };
    constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const auto vs = D3D12_SHADER_VISIBILITY_VERTEX;
    const auto ps = D3D12_SHADER_VISIBILITY_PIXEL;
    gfx = root({ table, RootCbv(0, vs), RootCbv(1, vs), RootCbv(2, vs), RootCbv(3, vs), RootCbv(4, vs), RootCbv(0, ps),
                   RootCbv(2, ps), constants },
        true);
    const D3D12_DESCRIPTOR_RANGE csr{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
    const D3D12_DESCRIPTOR_RANGE csu{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0 };
    D3D12_ROOT_PARAMETER t1 = table, t2 = table;
    t1.DescriptorTable = { 1, &csr };
    t2.DescriptorTable = { 1, &csu };
    t1.ShaderVisibility = t2.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    cmp = root({ RootCbv(0, D3D12_SHADER_VISIBILITY_ALL), t1, t2 }, false);

    const auto num = [](const char* s, int v) {
        std::string t = s;
        for (size_t p; (p = t.find("VARIANT")) != std::string::npos;) t.replace(p, 7, std::to_string(v));
        return t;
    };
    const auto pso = [&](const std::vector<uint8_t>& v, const std::vector<uint8_t>* p, const std::vector<D3D12_INPUT_ELEMENT_DESC>& il,
                         std::vector<DXGI_FORMAT> rts, bool depth_on, D3D12_CULL_MODE cull, bool blend, bool strip) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = gfx.Get();
        d.VS = { v.data(), v.size() };
        if (p) d.PS = { p->data(), p->size() };
        d.InputLayout = { il.data(), (UINT)il.size() };
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        (void)strip;
        d.NumRenderTargets = (UINT)rts.size();
        for (size_t i = 0; i < rts.size(); ++i) d.RTVFormats[i] = rts[i];
        d.SampleDesc.Count = 1;
        d.SampleMask = ~0u;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = cull;
        d.RasterizerState.DepthClipEnable = TRUE;
        for (auto& rt : d.BlendState.RenderTarget) {
            rt.RenderTargetWriteMask = 15;
            rt.BlendEnable = blend;
            rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        if (depth_on) {
            d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            d.DepthStencilState = { TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS_EQUAL };
        }
        ComPtr<ID3D12PipelineState> r;
        CHECK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&r)));
        return r;
    };
    const auto el = [](UINT i, DXGI_FORMAT f, UINT slot, UINT off) {
        return D3D12_INPUT_ELEMENT_DESC{ "ATTRIBUTE", i, f, slot, off, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
    };
    std::vector<D3D12_INPUT_ELEMENT_DESC> skinned{ el(0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0), el(1, DXGI_FORMAT_R8G8B8A8_SNORM, 1, 0),
        el(2, DXGI_FORMAT_R8G8B8A8_SNORM, 1, 4), el(3, DXGI_FORMAT_R8G8B8A8_UNORM, 2, 0), el(4, DXGI_FORMAT_R32G32_FLOAT, 3, 0),
        el(5, DXGI_FORMAT_R8G8B8A8_UINT, 4, 0), el(6, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4) };
    std::vector<std::wstring> defs;
    if (g_opt.morphs) {
        skinned.push_back(el(7, DXGI_FORMAT_R32G32B32_FLOAT, 6, 0));
        defs.push_back(L"MORPH");
    }
    auto odefs = defs;
    odefs.push_back(L"OUTLINE");
    const auto cvs = Compile(kCharVs, L"vs_6_0", defs);
    std::vector<std::wstring> pdefs;
    if (g_opt.fade) pdefs.push_back(L"FADE");
    const auto cps = Compile(kCharPs, L"ps_6_0", pdefs);
    pdefs.push_back(L"OUTLINE");
    const auto ovs = Compile(kCharVs, L"vs_6_0", odefs);
    const auto ops = Compile(kCharPs, L"ps_6_0", pdefs);
    const std::vector<DXGI_FORMAT> rts{ DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT };
    depth_pso = pso(cvs, nullptr, skinned, {}, true, D3D12_CULL_MODE_NONE, false, false);
    base_pso = pso(cvs, &cps, skinned, rts, true, D3D12_CULL_MODE_NONE, false, false);
    outline_pso = pso(ovs, &ops, skinned, rts, true, D3D12_CULL_MODE_FRONT, false, false);

    const std::vector<D3D12_INPUT_ELEMENT_DESC> flat{ el(0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0), el(1, DXGI_FORMAT_R8G8B8A8_SNORM, 1, 0),
        el(2, DXGI_FORMAT_R32G32_FLOAT, 2, 0) };
    constexpr int kVs = 8, kPs = 24;
    std::vector<std::vector<uint8_t>> vss, pss;
    for (int i = 0; i < kVs; ++i) vss.push_back(Compile(num(kSceneVs, i + 1), L"vs_6_0"));
    for (int i = 0; i < kPs; ++i) pss.push_back(Compile(num(kScenePs, i + 1), L"ps_6_0"));
    for (int i = 0; i < 160; ++i)
        scene_pso.push_back(pso(vss[i % kVs], i % 5 == 4 ? nullptr : &pss[i % kPs], flat,
            i % 5 == 4 ? std::vector<DXGI_FORMAT>{} : std::vector<DXGI_FORMAT>{ DXGI_FORMAT_R8G8B8A8_UNORM }, true,
            i & 1 ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE, (i & 2) != 0, false));
    const auto hps = Compile(kHudPs, L"ps_6_0");
    const auto uvs = Compile(kUiVs, L"vs_6_0");
    for (int i = 0; i < 6; ++i) {
        const auto ups = Compile(num(kUiPs, i + 1), L"ps_6_0");
        ui_pso.push_back(pso(uvs, &ups, {}, { DXGI_FORMAT_R8G8B8A8_UNORM }, false, D3D12_CULL_MODE_NONE, true, true));
    }
    hud_pso = pso(Compile(kHudVs, L"vs_6_0"), &hps,
        { el(0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0), el(1, DXGI_FORMAT_R32G32_FLOAT, 0, 16),
            el(2, DXGI_FORMAT_R32G32_FLOAT, 0, 24), el(3, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 32) },
        { DXGI_FORMAT_R8G8B8A8_UNORM }, false, D3D12_CULL_MODE_NONE, false, true);
    const auto cs = [&](const std::vector<uint8_t>& c) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = cmp.Get();
        d.CS = { c.data(), c.size() };
        ComPtr<ID3D12PipelineState> r;
        CHECK(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&r)));
        return r;
    };
    for (int i = 0; i < 12; ++i) cs_pso.push_back(cs(Compile(num(kSceneCs, i + 1), L"cs_6_0")));
    morph_load = cs(Compile(kMorphCs, L"cs_6_0", { L"LOADER" }));
    morph_scale = cs(Compile(kMorphCs, L"cs_6_0"));
}

void Renderer::Assets(const std::vector<CharacterData>& game, const std::vector<std::vector<Texture>>& textures)
{
    Rng rng{ 4242 };
    {
        struct V {
            float uv[4];
            float m[2];
            float p[2];
            uint32_t c;
        };
        V v[4] = {};
        for (int i = 0; i < 4; ++i) {
            v[i].p[0] = i & 1 ? -0.5f : -0.95f;
            v[i].p[1] = i & 2 ? -0.6f : -0.9f;
            v[i].c = 0xFFFFA000u;
        }
        static_assert(sizeof(V) == 36);
        hud_vb.bytes = sizeof v;
        hud_vb.res = Create(D3D12_HEAP_TYPE_UPLOAD, BufDesc(sizeof v), D3D12_RESOURCE_STATE_GENERIC_READ);
        void* p = nullptr;
        CHECK(hud_vb.res->Map(0, nullptr, &p));
        memcpy(p, v, sizeof v);
        hud_vb.res->Unmap(0, nullptr);
        hud_vb.va = hud_vb.res->GetGPUVirtualAddress();
    }
    for (int i = 0; i < 2500; ++i) idle.push_back(Create(D3D12_HEAP_TYPE_UPLOAD, BufDesc(256 + rng() % 4096), D3D12_RESOURCE_STATE_GENERIC_READ));
    for (size_t c = 0; c < game.size(); ++c) {
        Character ch;
        ch.data = game[c];
        std::vector<uint8_t> all;
        for (uint32_t s = 0; s < kStreams; ++s) {
            all.resize(Align(all.size(), 256));
            ch.stream_at[s] = all.size();
            all.insert(all.end(), game[c].streams[s].begin(), game[c].streams[s].end());
        }
        ch.vb = MakeBuffer(all.data(), all.size());
        ch.ib = MakeBuffer(game[c].indices.data(), game[c].indices.size() * 4);
        for (uint32_t t = 0; t < kComps * kCharTextures; ++t) {
            ch.tex[t] = MakeTex(textures[c][t]);
            ch.srv[t] = TexSrv(ch.tex[t].Get());
        }
        ch.morph = MakeBuffer(nullptr, (uint64_t)ch.data.vertices * 24, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        ch.morph_scale = MakeBuffer(nullptr, (uint64_t)ch.data.vertices * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ch.morph_uav = BufUav(ch.morph, DXGI_FORMAT_R32_SINT, 4);
        ch.morph_scale_uav = BufUav(ch.morph_scale, DXGI_FORMAT_R32_SINT, 4);
        chars.push_back(std::move(ch));
    }
    for (int i = 0; i < 96; ++i) {
        SceneMesh m;
        const uint32_t n = 64 + rng() % 64;
        std::vector<float> pos, uv;
        std::vector<int8_t> tan;
        std::vector<uint16_t> idx;
        for (uint32_t v = 0; v < n; ++v) {
            for (int k = 0; k < 3; ++k) pos.push_back((float)(rng() % 1000) / 500.0f - 1.0f);
            for (int k = 0; k < 4; ++k) tan.push_back((int8_t)rng());
            for (int k = 0; k < 2; ++k) uv.push_back((float)(rng() % 1000) / 1000.0f);
        }
        m.indices = i % 3 ? 300 + (rng() % 200) * 3 : 30 + (rng() % 70) * 3; // a third are small, as in a UE4 scene
        for (uint32_t k = 0; k < m.indices; ++k) idx.push_back((uint16_t)(rng() % n));
        m.pos = MakeBuffer(pos.data(), pos.size() * 4);
        m.tan = MakeBuffer(tan.data(), tan.size());
        m.uv = MakeBuffer(uv.data(), uv.size() * 4);
        m.ib = MakeBuffer(idx.data(), idx.size() * 2);
        meshes.push_back(std::move(m));
    }
    for (int i = 0; i < 48; ++i) {
        scene_tex.push_back(MakeTex(MakeTexture(128, 100 + i, (uint8_t)rng(), (uint8_t)rng(), (uint8_t)rng())));
        scene_srv.push_back(TexSrv(scene_tex.back().Get()));
    }
    std::vector<uint32_t> words(4096, 7);
    cs_in = MakeBuffer(words.data(), words.size() * 4);
    cs_out = MakeBuffer(nullptr, words.size() * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cs_srv = BufSrv(cs_in, DXGI_FORMAT_R32_UINT, 4);
    cs_uav = BufUav(cs_out, DXGI_FORMAT_R32_UINT, 4);
    std::vector<uint32_t> ids;
    std::vector<float> off;
    for (uint32_t i = 0; i < kMorphTargets; ++i) {
        ids.push_back(i * 5);
        for (int k = 0; k < 6; ++k) off.push_back(k == 0 ? 0.05f : 0.0f);
    }
    morph_ids = MakeBuffer(ids.data(), ids.size() * 4);
    morph_offsets = MakeBuffer(off.data(), off.size() * 4);
    morph_ids_srv = BufSrv(morph_ids, DXGI_FORMAT_R32_UINT, 4);
    morph_offsets_srv = BufSrv(morph_offsets, DXGI_FORMAT_R32_FLOAT, 4);

    const DXGI_FORMAT rts[3] = { DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT };
    D3D12_CLEAR_VALUE cv{};
    for (int i = 0; i < 3; ++i) {
        cv.Format = rts[i];
        target[i] = Create(D3D12_HEAP_TYPE_DEFAULT, TexDesc(kTarget, kTarget, 1, rts[i], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        dev->CreateRenderTargetView(target[i].Get(), nullptr, { rtv->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)i * rtv_inc });
    }
    cv.Format = rts[0];
    scene_target = Create(D3D12_HEAP_TYPE_DEFAULT, TexDesc(64, 64, 1, rts[0], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
    dev->CreateRenderTargetView(scene_target.Get(), nullptr, { rtv->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)3 * rtv_inc });
    D3D12_CLEAR_VALUE dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.DepthStencil.Depth = 1;
    depth = Create(D3D12_HEAP_TYPE_DEFAULT, TexDesc(kTarget, kTarget, 1, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL), D3D12_RESOURCE_STATE_DEPTH_WRITE, &dv);
    dev->CreateDepthStencilView(depth.Get(), nullptr, dsv->GetCPUDescriptorHandleForHeapStart());
    for (UINT i = 0; i < 2; ++i) {
        ComPtr<ID3D12Resource> bb;
        CHECK(swap->GetBuffer(i, IID_PPV_ARGS(&bb)));
        dev->CreateRenderTargetView(bb.Get(), nullptr, { rtv->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)(4 + i) * rtv_inc });
    }
    CHECK(up->Close());
    ID3D12CommandList* ls[] = { up.Get() };
    queue->ExecuteCommandLists(1, ls);
    Wait();
    up_keep.clear();
}

void Renderer::Begin(Recorder& r, bool compute)
{
    CHECK(r.alloc->Reset());
    CHECK(r.cl->Reset(r.alloc.Get(), nullptr));
    ID3D12DescriptorHeap* hs[] = { online.Get() };
    r.cl->SetDescriptorHeaps(1, hs);
    r.cl->SetGraphicsRootSignature(gfx.Get());
    if (compute) r.cl->SetComputeRootSignature(cmp.Get());
    r.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

struct ViewCb {
    float m[16];
    float pad[48];
};
static ViewCb ViewMatrix(float zoom)
{
    ViewCb v{};
    v.m[0] = v.m[5] = zoom;
    v.m[10] = 0.2f;
    v.m[14] = 0.5f;
    v.m[15] = 1;
    return v;
}

void Renderer::RecordScene(Recorder& r, int thread, int frame, int draws)
{
    ID3D12GraphicsCommandList* const cl = r.cl.Get();
    const D3D12_CPU_DESCRIPTOR_HANDLE rt{ rtv->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)3 * rtv_inc };
    const D3D12_CPU_DESCRIPTOR_HANDLE ds = dsv->GetCPUDescriptorHandleForHeapStart();
    cl->OMSetRenderTargets(1, &rt, FALSE, &ds);
    const D3D12_VIEWPORT vp{ 0, 0, 1, 1, 0, 1 };
    const D3D12_RECT sc{ 0, 0, 1, 1 };
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    const ViewCb view = ViewMatrix(1.0f);
    const uint64_t view_cb = r.ring.Push(&view, sizeof view);
    Rng rng{ (uint64_t)thread * 991 + 17 }; // the same draws every frame
    for (int i = 0; i < draws; ++i) {
        if (rng() % 10 < 6) cl->SetPipelineState(scene_pso[rng() % scene_pso.size()].Get());
        else if (!i) cl->SetPipelineState(scene_pso[0].Get());
        const SceneMesh& m = meshes[rng() % meshes.size()];
        float prim[128] = { (float)(rng() % 100) / 50.0f - 1.0f, (float)(frame & 1), 0 };
        float mat[64] = { 1, 1, 1, 1 };
        cl->SetGraphicsRootConstantBufferView(kRootVsB0, view_cb);
        cl->SetGraphicsRootConstantBufferView(kRootVsB2, r.ring.Push(prim, sizeof prim));
        cl->SetGraphicsRootConstantBufferView(kRootPsB0, view_cb);
        cl->SetGraphicsRootConstantBufferView(kRootPsB2, r.ring.Push(mat, sizeof mat));
        uint32_t srv[8];
        for (uint32_t& s : srv) s = scene_srv[rng() % scene_srv.size()];
        cl->SetGraphicsRootDescriptorTable(kRootPsTable, Table(r, srv, 8));
        if (i % 8 == 0) {
            const uint32_t c[4] = { (uint32_t)i, 1, 2, 3 };
            cl->SetGraphicsRoot32BitConstants(kRootConstants, 4, c, 0);
            cl->OMSetStencilRef((UINT)(i & 255));
        }
        const D3D12_VERTEX_BUFFER_VIEW vb[3] = { { m.pos.va, m.pos.bytes, 12 }, { m.tan.va, m.tan.bytes, 4 }, { m.uv.va, m.uv.bytes, 8 } };
        cl->IASetVertexBuffers(0, 3, vb);
        const D3D12_INDEX_BUFFER_VIEW ib{ m.ib.va, m.ib.bytes, DXGI_FORMAT_R16_UINT };
        cl->IASetIndexBuffer(&ib);
        cl->DrawIndexedInstanced(m.indices, 1, 0, 0, 0);
        if (i % 24 == 23) {
            Barrier(cl, scene_tex[(size_t)(i / 24 + thread * 11) % scene_tex.size()].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Barrier(cl, scene_tex[(size_t)(i / 24 + thread * 11) % scene_tex.size()].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
    }
}

void Renderer::BeginChars(Recorder& r, bool clear)
{
    ID3D12GraphicsCommandList* const cl = r.cl.Get();
    const D3D12_VIEWPORT vp{ 0, 0, kTarget, kTarget, 0, 1 };
    const D3D12_RECT sc{ 0, 0, kTarget, kTarget };
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    const float black[4] = {};
    for (int i = 0; clear && i < 3; ++i)
        cl->ClearRenderTargetView({ rtv->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)i * rtv_inc }, black, 0, nullptr);
}

Renderer::CharFrame Renderer::PrepareChars(Recorder& r, int frame) const
{
    CharFrame f;
    const ViewCb view = ViewMatrix(g_opt.zoom);
    f.view_cb = r.ring.Push(&view, sizeof view);
    const float light[64] = { 0.3f, 0.2f, 0.9f, 0 };
    f.light_cb = r.ring.Push(light, sizeof light);
    const bool hidden = g_opt.hide_from >= 0 && frame >= g_opt.hide_from && (g_opt.show_from < 0 || frame < g_opt.show_from);
    const int n = f.n = hidden ? (std::min)(1, (int)chars.size()) : (int)chars.size();
    // Skeletons: one constant buffer per character and component, this frame's pose and the last one's.
    std::vector<uint64_t>& bones = f.bones;
    bones.resize((size_t)n * kComps * 2);
    static thread_local std::vector<float> pose(768 * 4);
    for (int c = 0; c < n; ++c)
        for (uint32_t k = 0; k < kComps; ++k)
            for (int prev = 0; prev < 2; ++prev) {
                std::fill(pose.begin(), pose.end(), 0.0f);
                for (uint32_t b = 0; b < kBonesPerComp; ++b) {
                    const float a = 0.05f * std::sin((float)(frame - prev) * 0.1f + (float)(b + k * 7 + (uint32_t)c));
                    const float m[12] = { std::cos(a), 0, std::sin(a), 0, 0, 1, 0, 0, -std::sin(a), 0, std::cos(a), a * 0.1f };
                    memcpy(&pose[b * 12], m, sizeof m);
                }
                bones[((size_t)c * kComps + k) * 2 + (size_t)prev] = r.ring.Push(pose.data(), 12288);
            }
    return f;
}

// Shadow, depth, the base pass, outline: the passes a character takes.
int Renderer::RecordCharPass(Recorder& r, const CharFrame& f, int pass)
{
    ID3D12GraphicsCommandList* const cl = r.cl.Get();
    D3D12_CPU_DESCRIPTOR_HANDLE rt[3];
    for (int i = 0; i < 3; ++i) rt[i] = { rtv->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)i * rtv_inc };
    const D3D12_CPU_DESCRIPTOR_HANDLE ds = dsv->GetCPUDescriptorHandleForHeapStart();
    int draws = 0;
    {
        const bool depth_only = pass < 3;
        if (pass != 4) cl->ClearDepthStencilView(ds, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
        cl->OMSetRenderTargets(depth_only ? 0 : 3, depth_only ? nullptr : rt, FALSE, &ds);
        const float scale[32] = { 1.0f };
        const uint64_t pass_cb = r.ring.Push(scale, sizeof scale);
        for (int c = 0; c < f.n; ++c) {
            const Character& ch = chars[(size_t)c];
            const float x = ((float)c - (float)(chars.size() - 1) * 0.5f) * 0.42f;
            float prim[128] = { x, 0, 0, 1 };
            const uint64_t prim_cb = r.ring.Push(prim, sizeof prim);
            for (uint32_t k = 0; k < kComps; ++k) {
                cl->SetPipelineState(depth_only ? depth_pso.Get() : pass == 3 ? base_pso.Get() : outline_pso.Get());
                cl->SetGraphicsRootConstantBufferView(kRootVsB0, f.view_cb);
                cl->SetGraphicsRootConstantBufferView(kRootVsB1, pass_cb);
                cl->SetGraphicsRootConstantBufferView(kRootVsB2, prim_cb);
                cl->SetGraphicsRootConstantBufferView(kRootVsB3, f.bones[((size_t)c * kComps + k) * 2 + 1]);
                cl->SetGraphicsRootConstantBufferView(kRootVsB4, f.bones[((size_t)c * kComps + k) * 2]);
                if (!depth_only) {
                    // The rest is for --fade: three pixels in ten of a character that near are drawn.
                    const float tint[64] = { 1, 1, 1, 1, 1, 0, 0, 0, 0.5f, 0.6f, 0, 0, 1, 1 };
                    cl->SetGraphicsRootConstantBufferView(kRootPsB0, f.light_cb);
                    cl->SetGraphicsRootConstantBufferView(kRootPsB2, r.ring.Push(tint, sizeof tint));
                    uint32_t srv[8];
                    for (uint32_t t = 0; t < 8; ++t) srv[t] = t < kCharTextures ? ch.srv[k * kCharTextures + t] : scene_srv[t];
                    cl->SetGraphicsRootDescriptorTable(kRootPsTable, Table(r, srv, 8));
                }
                D3D12_VERTEX_BUFFER_VIEW vb[kStreams];
                for (uint32_t s = 0; s < kStreams; ++s)
                    vb[s] = { ch.vb.va + ch.stream_at[s], ch.data.vertices * kStrides[s], kStrides[s] };
                cl->IASetVertexBuffers(0, kStreams, vb);
                if (g_opt.morphs) {
                    const D3D12_VERTEX_BUFFER_VIEW mv{ ch.morph.va, ch.morph.bytes, 24 };
                    cl->IASetVertexBuffers(6, 1, &mv);
                }
                const D3D12_INDEX_BUFFER_VIEW ib{ ch.ib.va, ch.ib.bytes, DXGI_FORMAT_R32_UINT };
                cl->IASetIndexBuffer(&ib);
                cl->DrawIndexedInstanced(ch.data.count[k], 1, ch.data.first[k], 0, 0);
                ++draws;
            }
        }
    }
    return draws;
}

void Renderer::RecordCompute(Recorder& r, int frame)
{
    ID3D12GraphicsCommandList* const cl = r.cl.Get();
    if (g_opt.morphs)
        for (Character& ch : chars) {
            uint32_t cb[66 * 4] = {};
            for (uint32_t k = 0; k < 32 * 4; ++k) cb[k] = k ? kMorphTargets : 0;
            const float v = 0.5f + 0.5f * std::sin((float)frame * 0.05f);
            memcpy(&cb[32 * 4], &v, 4);
            cb[64 * 4] = kMorphTargets;
            cb[64 * 4 + 1] = ch.data.vertices;
            Barrier(cl, ch.morph.res.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const uint32_t srvs[2] = { morph_ids_srv, morph_offsets_srv };
            const uint32_t uavs[2] = { ch.morph_uav, ch.morph_scale_uav };
            for (int pass = 0; pass < 2; ++pass) {
                cl->SetPipelineState(pass ? morph_scale.Get() : morph_load.Get());
                cl->SetComputeRootConstantBufferView(0, r.ring.Push(cb, sizeof cb));
                cl->SetComputeRootDescriptorTable(1, Table(r, srvs, 2));
                cl->SetComputeRootDescriptorTable(2, Table(r, uavs, 2));
                cl->Dispatch(1, (pass ? ch.data.vertices : kMorphTargets) / 32 + 1, 1);
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                b.UAV.pResource = ch.morph.res.Get();
                cl->ResourceBarrier(1, &b);
            }
            Barrier(cl, ch.morph.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        }
    for (int i = 0; i < g_opt.dispatches; ++i) {
        const uint32_t cb[4] = { (uint32_t)i };
        cl->SetPipelineState(cs_pso[(size_t)(i / 2) % cs_pso.size()].Get());
        cl->SetComputeRootConstantBufferView(0, r.ring.Push(cb, sizeof cb));
        const uint32_t srvs[2] = { cs_srv, cs_srv };
        const uint32_t uavs[2] = { cs_uav, cs_uav };
        cl->SetComputeRootDescriptorTable(1, Table(r, srvs, 2));
        cl->SetComputeRootDescriptorTable(2, Table(r, uavs, 2));
        cl->Dispatch(1, 1, 1);
    }
}

void Renderer::RecordUi(Recorder& r, int, int draws, ID3D12Resource* back, D3D12_CPU_DESCRIPTOR_HANDLE back_rtv)
{
    ID3D12GraphicsCommandList* const cl = r.cl.Get();
    Barrier(cl, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_VIEWPORT vp{ 0, 0, 640, 360, 0, 1 };
    const D3D12_RECT sc{ 0, 0, 8, 8 };
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &back_rtv, FALSE, nullptr);
    const float black[4] = {};
    cl->ClearRenderTargetView(back_rtv, black, 0, nullptr);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    for (int i = 0; i < draws; ++i) {
        const float rect[64] = { -1, -1, 0.1f, 0.1f };
        if (i % 3 == 0) cl->SetPipelineState(ui_pso[(size_t)(i / 3) % ui_pso.size()].Get());
        cl->SetGraphicsRootConstantBufferView(kRootVsB0, r.ring.Push(rect, sizeof rect));
        uint32_t srv[8];
        for (uint32_t k = 0; k < 8; ++k) srv[k] = scene_srv[(size_t)(i + (int)k) % scene_srv.size()];
        cl->SetGraphicsRootDescriptorTable(kRootPsTable, Table(r, srv, 8));
        cl->DrawInstanced(4, 1, 0, 0);
    }
    const D3D12_RECT all{ 0, 0, 640, 360 };
    cl->RSSetScissorRects(1, &all);
    cl->SetPipelineState(hud_pso.Get());
    const D3D12_VERTEX_BUFFER_VIEW vb{ hud_vb.va, hud_vb.bytes, 36 };
    cl->IASetVertexBuffers(0, 1, &vb);
    cl->DrawInstanced(4, 1, 0, 0);
    Barrier(cl, back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
}

// One triangle's bottom-level structure: enough for the game to count as ray tracing.
void Renderer::BuildAccel(ID3D12GraphicsCommandList* cl)
{
    ComPtr<ID3D12Device5> d5;
    ComPtr<ID3D12GraphicsCommandList4> c4;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o{};
    CHECK(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o, sizeof o));
    REQUIRE(o.RaytracingTier != D3D12_RAYTRACING_TIER_NOT_SUPPORTED);
    CHECK(dev.As(&d5));
    CHECK(cl->QueryInterface(IID_PPV_ARGS(&c4)));
    const float v[9] = { 0, 0, 0, 1, 0, 0, 0, 1, 0 };
    accel_in.res = Create(D3D12_HEAP_TYPE_UPLOAD, BufDesc(sizeof v), D3D12_RESOURCE_STATE_GENERIC_READ);
    void* p = nullptr;
    CHECK(accel_in.res->Map(0, nullptr, &p));
    memcpy(p, v, sizeof v);
    accel_in.res->Unmap(0, nullptr);
    D3D12_RAYTRACING_GEOMETRY_DESC g{};
    g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    g.Triangles.VertexBuffer = { accel_in.res->GetGPUVirtualAddress(), 12 };
    g.Triangles.VertexCount = 3;
    g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b{};
    b.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    b.Inputs.NumDescs = 1;
    b.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    b.Inputs.pGeometryDescs = &g;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO n{};
    d5->GetRaytracingAccelerationStructurePrebuildInfo(&b.Inputs, &n);
    D3D12_RESOURCE_DESC rd = BufDesc(Align(n.ResultDataMaxSizeInBytes, 256));
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    accel = Create(D3D12_HEAP_TYPE_DEFAULT, rd, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    rd.Width = Align(n.ScratchDataSizeInBytes, 256);
    accel_scratch = Create(D3D12_HEAP_TYPE_DEFAULT, rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    b.DestAccelerationStructureData = accel->GetGPUVirtualAddress();
    b.ScratchAccelerationStructureData = accel_scratch->GetGPUVirtualAddress();
    c4->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
}

uint64_t Renderer::TargetHash(std::vector<uint8_t>* pixels)
{
    CHECK(up_alloc->Reset());
    CHECK(up->Reset(up_alloc.Get(), nullptr));
    const uint32_t pitch = kTarget * 4;
    auto rb = Create(D3D12_HEAP_TYPE_READBACK, BufDesc((uint64_t)pitch * kTarget), D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(up.Get(), target[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{ target[0].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
    D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
    dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, kTarget, kTarget, 1, pitch };
    up->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(up.Get(), target[0].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    CHECK(up->Close());
    ID3D12CommandList* ls[] = { up.Get() };
    queue->ExecuteCommandLists(1, ls);
    Wait();
    void* p = nullptr;
    CHECK(rb->Map(0, nullptr, &p));
    const uint64_t h = Fnv1a64(p, (size_t)pitch * kTarget);
    if (pixels) pixels->assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + (size_t)pitch * kTarget);
    rb->Unmap(0, nullptr);
    return h;
}

static void WriteBmp(const std::string& path, std::vector<uint8_t> px, LONG width, LONG height)
{
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof ih;
    ih.biWidth = width;
    ih.biHeight = -height;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof fh + sizeof ih;
    fh.bfSize = fh.bfOffBits + (DWORD)px.size();
    for (size_t i = 0; i < px.size(); i += 4) std::swap(px[i], px[i + 2]);
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(&fh), sizeof fh);
    f.write(reinterpret_cast<const char*>(&ih), sizeof ih);
    f.write(reinterpret_cast<const char*>(px.data()), (std::streamsize)px.size());
}

void Renderer::SaveImage(const std::string& path)
{
    std::vector<uint8_t> px;
    TargetHash(&px);
    WriteBmp(path, std::move(px), kTarget, kTarget);
}

void Renderer::SaveBack(const std::string& path, ID3D12Resource* back)
{
    CHECK(up_alloc->Reset());
    CHECK(up->Reset(up_alloc.Get(), nullptr));
    constexpr UINT pitch = 640 * 4;
    auto rb = Create(D3D12_HEAP_TYPE_READBACK, BufDesc((uint64_t)pitch * 360), D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(up.Get(), back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{ back, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
    D3D12_TEXTURE_COPY_LOCATION dst{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
    dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, 640, 360, 1, pitch };
    up->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(up.Get(), back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    CHECK(up->Close());
    ID3D12CommandList* ls[] = { up.Get() };
    queue->ExecuteCommandLists(1, ls);
    Wait();
    void* p = nullptr;
    CHECK(rb->Map(0, nullptr, &p));
    WriteBmp(path, { static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + (size_t)pitch * 360 }, 640, 360);
    rb->Unmap(0, nullptr);
}

// ---------------------------------------------------------------------------------------------- keys

// The bench's window is on a desktop without input, and its runs are short: the add-on's own imports are answered here.
static std::atomic<int> g_frame{ 0 };
static HWND g_window = nullptr;

static SHORT WINAPI BenchKeyState(int vk)
{
    for (const auto& [from, keys] : g_opt.keys)
        if (g_frame >= from && g_frame < from + 4)
            for (const int k : keys)
                if (k == vk) return (SHORT)0x8000;
    return 0;
}

static HWND WINAPI BenchForeground()
{
    return g_window;
}

// A bench is not heard, whatever the scripts it loads are warned of.
static BOOL WINAPI NoBeep(DWORD, DWORD)
{
    return TRUE;
}
static BOOL WINAPI NoMessageBeep(UINT)
{
    return TRUE;
}

static ULONGLONG WINAPI BenchTicks()
{
    static const ULONGLONG start = GetTickCount64();
    return start + (GetTickCount64() - start) * (ULONGLONG)g_opt.clock_rate;
}

static void AnswerImports()
{
    auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"wwmi_dx12.addon64"));
    if (!base) return;
    const bool played = !g_opt.keys.empty() || g_opt.clock_rate != 1;
    BenchTicks();
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    const HMODULE user = GetModuleHandleW(L"user32.dll");
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    const std::pair<const void*, const void*> swap_in[] = {
        { reinterpret_cast<const void*>(GetProcAddress(kernel, "Beep")), reinterpret_cast<const void*>(&NoBeep) },
        { reinterpret_cast<const void*>(GetProcAddress(user, "MessageBeep")), reinterpret_cast<const void*>(&NoMessageBeep) },
        { reinterpret_cast<const void*>(GetProcAddress(user, "GetAsyncKeyState")), reinterpret_cast<const void*>(&BenchKeyState) },
        { reinterpret_cast<const void*>(GetProcAddress(user, "GetForegroundWindow")), reinterpret_cast<const void*>(&BenchForeground) },
        { reinterpret_cast<const void*>(GetProcAddress(kernel, "GetTickCount64")),
            reinterpret_cast<const void*>(&BenchTicks) },
    };
    int done = 0;
    for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + rva); d->Name; ++d)
        for (auto* t = reinterpret_cast<const void**>(base + d->FirstThunk); *t; ++t)
            for (const auto& [was, now] : std::span(swap_in).first(played ? std::size(swap_in) : 2))
                if (*t == was) {
                    DWORD old = 0;
                    REQUIRE(VirtualProtect(t, sizeof *t, PAGE_READWRITE, &old));
                    *t = now;
                    VirtualProtect(t, sizeof *t, old, &old);
                    ++done;
                }
    REQUIRE(done >= (played ? 4 : 1)); // MessageBeep is a debug build's
}

// ---------------------------------------------------------------------------------------------- the sampling profiler

struct Sampler {
    struct Sym {
        uint64_t rva;
        std::string name;
        std::string file; // <library:><object file>
    };
    std::vector<Sym> syms; // of the add-on, from its .map
    uint8_t* addon = nullptr;
    size_t addon_size = 0;
    bool lined = false; // its .pdb was read
    std::vector<DWORD> tids;
    std::vector<std::atomic<bool>> busy; // per thread: between the clock reads of its job
    std::vector<int> group; // per thread: whose report its samples go to
    std::atomic<bool> on{ false };
    std::atomic<bool> stop{ false };
    std::thread th;
    struct Node { // a function of the add-on, or the module it called last, and what ran below it
        uint32_t n = 0;
        std::map<std::string, Node> below;
    };
    struct Report {
        Node tree; // from the outermost call of the add-on on; a function that is on the path already is gone back to
        std::map<std::string, uint32_t> self; // module!function
        std::map<std::string, uint32_t> files; // ... the same by object file of the add-on
        std::map<std::string, uint32_t> lines; // ... by line of its source, if its .pdb lies beside the .map
        std::map<std::string, uint32_t> incl; // each add-on function on the stack, once per sample
        std::map<std::string, uint32_t> under; // <add-on function nearest the leaf> > <leaf outside it>
        uint32_t samples = 0;
        uint32_t in_addon = 0;
        uint32_t in_modules = 0;
    };
    std::map<int, Report> reports;

    void LoadMap()
    {
        const HMODULE m = GetModuleHandleW(L"wwmi_dx12.addon64");
        if (!m) return;
        addon = reinterpret_cast<uint8_t*>(m);
        const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(addon + reinterpret_cast<IMAGE_DOS_HEADER*>(addon)->e_lfanew);
        addon_size = nt->OptionalHeader.SizeOfImage;
        std::ifstream f(g_opt.map);
        uint64_t base = 0;
        for (std::string l; std::getline(f, l);) {
            if (const size_t p = l.find("Preferred load address is "); p != std::string::npos) base = std::stoull(l.substr(p + 26), nullptr, 16);
            char name[2048];
            unsigned seg = 0;
            unsigned long long off = 0, va = 0;
            if (base && sscanf_s(l.c_str(), " %x:%llx %2047s %llx", &seg, &off, name, (unsigned)sizeof name, &va) == 4 && seg == 1)
                syms.push_back({ va - base, name, l.substr(l.find_last_of(' ') + 1) });
        }
        std::sort(syms.begin(), syms.end(), [](const Sym& a, const Sym& b) { return a.rva < b.rva; });
        fs::path pdb = g_opt.map;
        pdb.replace_extension(L".pdb");
        if (!fs::exists(pdb)) return;
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_EXACT_SYMBOLS);
        SymInitializeW(GetCurrentProcess(), pdb.parent_path().c_str(), FALSE);
        lined = SymLoadModuleExW(GetCurrentProcess(), nullptr, pdb.c_str(), nullptr, (DWORD64)addon, (DWORD)addon_size, nullptr, 0) != 0;
    }
    std::unordered_map<uint64_t, std::pair<std::string, bool>> names;
    const std::string& Name(uint64_t ip, bool* ours)
    {
        const auto [i, added] = names.try_emplace(ip);
        if (added) i->second.first = FindName(ip, &i->second.second);
        *ours = i->second.second;
        return i->second.first;
    }
    std::string LineOf(uint64_t ip) const
    {
        if (!lined || ip < (uint64_t)addon || ip >= (uint64_t)addon + addon_size) return {};
        IMAGEHLP_LINE64 line{ sizeof line };
        DWORD into = 0;
        if (!SymGetLineFromAddr64(GetCurrentProcess(), ip, &into, &line)) return {};
        return fs::path(line.FileName).filename().string() + ":" + std::to_string(line.LineNumber);
    }
    // The object file the code at ip came from; a module's name for what is not the add-on's.
    std::string FileOf(uint64_t ip)
    {
        bool ours = false;
        const std::string& name = Name(ip, &ours);
        if (!ours) return name;
        const auto it = std::upper_bound(syms.begin(), syms.end(), ip - (uint64_t)addon, [](uint64_t v, const Sym& s) { return v < s.rva; });
        return it == syms.begin() ? "addon" : std::prev(it)->file;
    }
    std::string FindName(uint64_t ip, bool* ours)
    {
        *ours = false;
        if (addon && ip >= (uint64_t)addon && ip < (uint64_t)addon + addon_size) {
            *ours = true;
            const uint64_t rva = ip - (uint64_t)addon;
            auto it = std::upper_bound(syms.begin(), syms.end(), rva, [](uint64_t v, const Sym& s) { return v < s.rva; });
            if (it == syms.begin()) return "addon";
            char out[512];
            const std::string& n = std::prev(it)->name;
            if (UnDecorateSymbolName(n.c_str(), out, sizeof out, UNDNAME_NAME_ONLY)) return out;
            return n;
        }
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(ip), &m)) return "?";
        char path[MAX_PATH];
        GetModuleFileNameA(m, path, MAX_PATH);
        return fs::path(path).filename().string();
    }
    static int Walk(HANDLE t, uint64_t* ips, int cap)
    {
        CONTEXT c{};
        c.ContextFlags = CONTEXT_FULL;
        if (!GetThreadContext(t, &c)) return 0;
        int n = 0;
        __try {
            while (n < cap && c.Rip) {
                ips[n++] = c.Rip;
                DWORD64 base = 0;
                const PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
                if (!fn) {
                    c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
                    c.Rsp += 8;
                    continue;
                }
                PVOID handler = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fn, &c, &handler, &frame, nullptr);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return n;
    }
    void Run()
    {
        std::vector<HANDLE> hs;
        for (DWORD t : tids) hs.push_back(OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, t));
        std::vector<std::pair<int, std::vector<uint64_t>>> kept;
        while (!stop) {
            if (!on) {
                Sleep(0);
                continue;
            }
            for (size_t k = 0; k < hs.size(); ++k) {
                uint64_t ips[48];
                if (!on || !busy[k] || SuspendThread(hs[k]) == (DWORD)-1) continue;
                const int n = busy[k] ? Walk(hs[k], ips, 48) : 0;
                ResumeThread(hs[k]);
                if (n) kept.emplace_back(group[k], std::vector<uint64_t>(ips, ips + n));
            }
            for (const auto until = NowNs() + 20000; NowNs() < until;) YieldProcessor();
        }
        for (HANDLE h : hs) CloseHandle(h);
        for (const auto& [g, s] : kept) {
            auto& [tree, self, files, lines, incl, under, samples, in_addon, in_modules] = reports[g];
            ++samples;
            if (const std::string at = LineOf(s[0]); !at.empty()) ++lines[at];
            ++files[FileOf(s[0])];
            NoteTree(tree, s);
            bool ours = false;
            const std::string leaf = Name(s[0], &ours);
            ++self[(ours ? "addon!" : "") + leaf];
            std::vector<std::string> seen;
            std::string near_leaf;
            bool named = false;
            for (uint64_t ip : s) {
                bool o = false;
                const std::string n = Name(ip, &o);
                if (!o) continue;
                // Who takes a lock or memory says more than that somebody does.
                static const char* const kPlain[] = { "mtx_do_lock", "_Mtx_unlock", "_Mtx_lock", "operator new", "operator delete",
                    "_malloc_base", "_free_base", "__RTDynamicCast" };
                const bool plain = std::any_of(std::begin(kPlain), std::end(kPlain), [&](const char* f) { return n == f; });
                if (near_leaf.empty() || (!named && !plain)) near_leaf = near_leaf.empty() ? n : n + " > " + near_leaf;
                named |= !plain;
                if (std::find(seen.begin(), seen.end(), n) == seen.end()) seen.push_back(n);
            }
            if (!seen.empty()) ++in_addon;
            if (std::any_of(seen.begin(), seen.end(), OfModule)) ++in_modules;
            for (const auto& n : seen) ++incl[n];
            if ((!ours || near_leaf.find(" > ") != near_leaf.npos) && !near_leaf.empty()) ++under[near_leaf + " > " + leaf];
        }
    }
    void Write(const std::string& path)
    {
        for (auto& [g, r] : reports) WriteOne(path + "." + kCategoryNames[g] + ".txt", r);
    }
    // Of a module of the engine's Mira folder that is a feature, and not one of the ways its scripts are kept.
    static bool OfModule(const std::string& name)
    {
        if (name.find("MiraDx12::") != name.npos || name.find("MiraPort::") != name.npos) return true;
        if (name.find("Mira::") == name.npos) return false;
        for (const char* const own : { "CommandText", "ViewResources", "ShaderCompiles", "LoadMemory", "ScriptFiles" })
            if (name.find(own) != name.npos) return false;
        return true;
    }
    static void WriteOne(const std::string& path, const Report& r)
    {
        const auto& [tree, self, files, lines, incl, under, samples, in_addon, in_modules] = r;
        std::ofstream f(path);
        f << samples << " samples while recording, " << in_addon << " with the add-on on the stack, " << in_modules << " in a module of Mira\n";
        const auto dump = [&](const char* title, const std::map<std::string, uint32_t>& m, size_t top) {
            std::vector<std::pair<uint32_t, std::string>> v;
            for (const auto& [k, n] : m) v.emplace_back(n, k);
            std::sort(v.rbegin(), v.rend());
            f << "\n== " << title << "\n";
            for (size_t i = 0; i < v.size() && i < top; ++i) {
                char b[32];
                snprintf(b, sizeof b, "%6.2f%%  ", 100.0 * v[i].first / (std::max)(1u, samples));
                f << b << v[i].second << "\n";
            }
        };
        dump("self", self, 70);
        dump("self, by object file", files, 60);
        if (!lines.empty()) dump("self, by line", lines, 120);
        dump("inclusive, add-on functions", incl, 90);
        dump("called from the add-on", under, 60);
        f << "\n== tree\n";
        WriteTree(f, tree, samples, 0);
    }
    void NoteTree(Node& tree, const std::vector<uint64_t>& stack)
    {
        std::vector<std::pair<const std::string*, Node*>> path;
        Node* at = &tree;
        ++at->n;
        for (size_t i = stack.size(); i-- > 0;) {
            bool ours = false;
            const std::string& name = Name(stack[i], &ours);
            if (!ours && (i || path.empty())) continue;
            const auto seen = std::find_if(path.begin(), path.end(), [&](const auto& p) { return *p.first == name; });
            if (seen != path.end()) {
                at = seen->second;
                path.erase(seen + 1, path.end());
                continue;
            }
            at = &at->below[name];
            path.emplace_back(&name, at);
        }
        for (const auto& [name, node] : path) ++node->n;
    }
    static void WriteTree(std::ofstream& f, const Node& node, uint32_t samples, int depth)
    {
        std::vector<std::pair<const std::string*, const Node*>> order;
        uint32_t self = node.n;
        for (const auto& [name, below] : node.below) {
            self -= (std::min)(self, below.n);
            order.emplace_back(&name, &below);
        }
        std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.second->n > b.second->n; });
        char line[64];
        const auto head = [&](uint32_t n) {
            snprintf(line, sizeof line, "%6.2f%%  %*s", 100.0 * n / (std::max)(1u, samples), depth * 2, "");
            f << line;
        };
        if (depth && !order.empty() && self * 400ull >= samples) head(self), f << "(itself)\n";
        for (const auto& [name, below] : order) {
            if (below->n * 400ull < samples) continue;
            head(below->n);
            f << name->substr(0, 110) << "\n";
            WriteTree(f, *below, samples, depth + 1);
        }
    }
};

// ---------------------------------------------------------------------------------------------- the add-on's memory

// What the add-on holds at the end, by the functions that took it: blocks of the heap from its imports, and the
// resources made while it was on the stack, which the software adapter has in this process as well. Everything is a
// little slower with this.
struct MemoryTally {
    static constexpr int kDepth = 40;
    struct Block {
        void* stack[kDepth];
        USHORT frames = 0;
        size_t bytes = 0;
        int kind = 0; // 0 = heap, else 1 + D3D12_HEAP_TYPE
    };
    // A heap of its own, to leave the one that is looked at as it is.
    template <class T> struct Apart {
        using value_type = T;
        Apart() = default;
        template <class U> Apart(const Apart<U>&) {}
        T* allocate(size_t n) { return static_cast<T*>(heap_alloc(own_heap, 0, n * sizeof(T))); }
        void deallocate(T* p, size_t) { heap_free(own_heap, 0, p); }
        bool operator==(const Apart&) const { return true; }
    };
    using Blocks = std::unordered_map<void*, Block, std::hash<void*>, std::equal_to<void*>, Apart<std::pair<void* const, Block>>>;
    static inline HANDLE own_heap = nullptr;
    static inline SRWLOCK lock = SRWLOCK_INIT;
    static inline Blocks* blocks = nullptr;
    static inline uint8_t* addon = nullptr;
    static inline size_t addon_size = 0;
    static inline decltype(&HeapAlloc) heap_alloc;
    static inline decltype(&HeapReAlloc) heap_realloc;
    static inline decltype(&HeapFree) heap_free;
    static inline decltype(&VirtualAlloc) virtual_alloc;
    static inline decltype(&VirtualFree) virtual_free;
    static inline thread_local bool t_inside = false;

    static bool Ours(const void* ip) { return ip >= addon && ip < addon + addon_size; }
    static void Add(void* p, size_t bytes, int kind)
    {
        if (!p || t_inside) return;
        t_inside = true;
        Block b;
        b.frames = RtlCaptureStackBackTrace(2, kDepth, b.stack, nullptr);
        b.bytes = bytes;
        b.kind = kind;
        if (std::any_of(b.stack, b.stack + b.frames, Ours)) {
            AcquireSRWLockExclusive(&lock);
            (*blocks)[p] = b;
            ReleaseSRWLockExclusive(&lock);
        }
        t_inside = false;
    }
    static void Remove(void* p)
    {
        if (!p || t_inside) return;
        t_inside = true;
        AcquireSRWLockExclusive(&lock);
        blocks->erase(p);
        ReleaseSRWLockExclusive(&lock);
        t_inside = false;
    }
    static LPVOID WINAPI Alloc(HANDLE heap, DWORD flags, SIZE_T n)
    {
        void* const p = heap_alloc(heap, flags, n);
        Add(p, n, 0);
        return p;
    }
    static LPVOID WINAPI ReAlloc(HANDLE heap, DWORD flags, LPVOID was, SIZE_T n)
    {
        void* const p = heap_realloc(heap, flags, was, n);
        if (p) Remove(was);
        Add(p, n, 0);
        return p;
    }
    static BOOL WINAPI Free(HANDLE heap, DWORD flags, LPVOID p)
    {
        Remove(p);
        return heap_free(heap, flags, p);
    }
    static LPVOID WINAPI Pages(LPVOID at, SIZE_T n, DWORD type, DWORD protect)
    {
        void* const p = virtual_alloc(at, n, type, protect);
        if (type & MEM_COMMIT) Add(p, n, 0);
        return p;
    }
    static BOOL WINAPI FreePages(LPVOID p, SIZE_T n, DWORD type)
    {
        Remove(p);
        return virtual_free(p, n, type);
    }

    // Goes when the resource does.
    struct Gone final : IUnknown {
        std::atomic<ULONG> refs{ 1 };
        void* res;
        explicit Gone(void* r) : res(r) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { return *out = nullptr, E_NOINTERFACE; }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG left = --refs;
            if (left) return left;
            Remove(res);
            delete this;
            return 0;
        }
    };
    static void Made(void* made, size_t bytes, int heap)
    {
        static const GUID kMark = { 0x5b1d7c11, 0x2f6c, 0x4f0e, { 0x93, 0x5a, 0x10, 0x6d, 0x7e, 0x21, 0x44, 0x9b } };
        ComPtr<ID3D12Object> object;
        if (!made || FAILED(static_cast<IUnknown*>(made)->QueryInterface(IID_PPV_ARGS(&object)))) return;
        Add(object.Get(), bytes, 1 + heap);
        ComPtr<IUnknown> mark;
        mark.Attach(new Gone(object.Get()));
        object->SetPrivateDataInterface(kMark, mark.Get());
    }
    using Committed = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    static inline Committed committed;
    static HRESULT STDMETHODCALLTYPE MakeCommitted(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS flags,
        const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out)
    {
        const HRESULT hr = committed(dev, hp, flags, d, state, clear, iid, out);
        if (SUCCEEDED(hr) && out) Made(*out, (size_t)dev->GetResourceAllocationInfo(0, 1, d).SizeInBytes, (int)hp->Type);
        return hr;
    }
    using Heap = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**);
    static inline Heap heap_make;
    static HRESULT STDMETHODCALLTYPE MakeHeap(ID3D12Device* dev, const D3D12_HEAP_DESC* d, REFIID iid, void** out)
    {
        const HRESULT hr = heap_make(dev, d, iid, out);
        if (SUCCEEDED(hr) && out) Made(*out, (size_t)d->SizeInBytes, (int)d->Properties.Type);
        return hr;
    }
    // The device the add-on uses, behind ReShade's.
    static void WatchDevice(ID3D12Device* dev)
    {
        static const GUID kUnwrapped = { 0x7f2c9a11, 0x3b4e, 0x4d6a, { 0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42 } };
        ID3D12Device* real = nullptr;
        if (FAILED(dev->QueryInterface(kUnwrapped, reinterpret_cast<void**>(&real)))) real = dev;
        const auto hook = [table = *reinterpret_cast<void***>(real)](int at, auto& was, auto now) {
            DWORD old = 0;
            REQUIRE(VirtualProtect(table + at, sizeof(void*), PAGE_READWRITE, &old));
            was = reinterpret_cast<std::decay_t<decltype(was)>>(table[at]);
            table[at] = reinterpret_cast<void*>(now);
            VirtualProtect(table + at, sizeof(void*), old, &old);
        };
        hook(27, committed, &MakeCommitted);
        hook(28, heap_make, &MakeHeap);
    }

    struct Notice { // LDR_DLL_LOADED_NOTIFICATION_DATA
        ULONG flags;
        const UNICODE_STRING* path;
        const UNICODE_STRING* name;
        void* base;
        ULONG size;
    };
    // Its imports are bound and none of it has run.
    static void CALLBACK Loaded(ULONG reason, const Notice* n, void*)
    {
        if (reason != 1 || _wcsnicmp(n->name->Buffer, L"wwmi_dx12.addon64", 17)) return;
        addon = static_cast<uint8_t*>(n->base);
        addon_size = n->size;
        const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(addon + reinterpret_cast<const IMAGE_DOS_HEADER*>(addon)->e_lfanew);
        const DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
        const std::pair<const void*, const void*> swap_in[] = {
            { reinterpret_cast<const void*>(heap_alloc), reinterpret_cast<const void*>(&Alloc) },
            { reinterpret_cast<const void*>(heap_realloc), reinterpret_cast<const void*>(&ReAlloc) },
            { reinterpret_cast<const void*>(heap_free), reinterpret_cast<const void*>(&Free) },
            { reinterpret_cast<const void*>(virtual_alloc), reinterpret_cast<const void*>(&Pages) },
            { reinterpret_cast<const void*>(virtual_free), reinterpret_cast<const void*>(&FreePages) },
        };
        for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(addon + rva); d->Name; ++d)
            for (auto* t = reinterpret_cast<const void**>(addon + d->FirstThunk); *t; ++t)
                for (const auto& [was, now] : swap_in)
                    if (*t == was) {
                        DWORD old = 0;
                        VirtualProtect(t, sizeof *t, PAGE_READWRITE, &old);
                        *t = now;
                        VirtualProtect(t, sizeof *t, old, &old);
                    }
    }
    static void Start()
    {
        const HMODULE k = GetModuleHandleW(L"kernel32.dll");
        const auto of = [k](auto& fn, const char* name) { fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(k, name)); };
        of(heap_alloc, "HeapAlloc");
        of(heap_realloc, "HeapReAlloc");
        of(heap_free, "HeapFree");
        of(virtual_alloc, "VirtualAlloc");
        of(virtual_free, "VirtualFree");
        own_heap = HeapCreate(0, 0, 0);
        blocks = new Blocks;
        using Register = LONG(NTAPI*)(ULONG, void(CALLBACK*)(ULONG, const Notice*, void*), void*, void**);
        void* cookie = nullptr;
        reinterpret_cast<Register>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"))(0, &Loaded, nullptr, &cookie);
    }
    // The whole process, to be held against a run without the add-on: its heap and what is committed besides.
    static void WriteProcess(std::ofstream& f)
    {
        char line[160];
        HANDLE heaps[64];
        const DWORD count = (std::min)(GetProcessHeaps(64, heaps), 64ul);
        size_t committed_by_heaps = 0;
        for (DWORD i = 0; i < count; ++i) {
            if (heaps[i] == own_heap) continue;
            HEAP_SUMMARY h{ sizeof h };
            if (!HeapSummary(heaps[i], 0, &h)) continue;
            committed_by_heaps += h.cbCommitted;
            snprintf(line, sizeof line, "heap %lu: %.1f MB taken of %.1f MB committed\n", i, h.cbAllocated / 1048576.0, h.cbCommitted / 1048576.0);
            if (h.cbCommitted > 1 << 20) f << line;
        }
        std::map<void*, size_t> by;
        size_t all_private = 0;
        size_t written_images = 0;
        MEMORY_BASIC_INFORMATION m;
        for (char* at = nullptr; VirtualQuery(at, &m, sizeof m); at = static_cast<char*>(m.BaseAddress) + m.RegionSize) {
            if (m.State != MEM_COMMIT) continue;
            if (m.Type == MEM_PRIVATE) {
                by[m.AllocationBase] += m.RegionSize;
                all_private += m.RegionSize;
            } else if (m.Type == MEM_IMAGE && (m.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)))
                written_images += m.RegionSize;
        }
        std::map<size_t, size_t> sizes;
        for (const auto& [base, bytes] : by) ++sizes[bytes];
        snprintf(line, sizeof line, "private: %.1f MB, %.1f MB of them in heaps; data of modules: %.1f MB\n", all_private / 1048576.0,
            committed_by_heaps / 1048576.0, written_images / 1048576.0);
        f << line;
        std::vector<std::pair<size_t, size_t>> order;
        for (const auto& [bytes, n] : sizes) order.emplace_back(bytes * n, bytes);
        std::sort(order.rbegin(), order.rend());
        for (size_t i = 0; i < order.size() && i < 24; ++i) {
            snprintf(line, sizeof line, "%9.1f MB in regions of %9.1f KB\n", order[i].first / 1048576.0, order[i].second / 1024.0);
            f << line;
        }
    }
    static void Write(const std::string& path)
    {
        t_inside = true;
        Sampler names;
        names.LoadMap();
        struct Sum {
            size_t n = 0;
            size_t bytes = 0;
        };
        std::map<std::string, Sum> by[6];
        Sum all[6];
        AcquireSRWLockExclusive(&lock);
        for (const auto& [p, b] : *blocks) {
            std::string key;
            int named = 0;
            for (int i = 0; i < b.frames && named < 5; ++i) {
                bool ours = false;
                const std::string& n = names.Name((uint64_t)b.stack[i], &ours);
                if (!ours || n.starts_with("std::") || n.find("malloc") != n.npos || n.find("operator new") != n.npos) continue;
                key += (named++ ? " < " : "") + n.substr(0, 90);
            }
            for (Sum* const s : { &by[b.kind][key], &all[b.kind] }) ++s->n, s->bytes += b.bytes;
        }
        ReleaseSRWLockExclusive(&lock);
        std::ofstream f(path);
        WriteProcess(f);
        static const char* const kKinds[6] = { "heap", "default", "default", "upload", "readback", "custom" };
        for (int k = 0; k < 6; ++k) {
            if (!all[k].n) continue;
            char line[64];
            snprintf(line, sizeof line, "== %s: %.1f MB in %zu\n", kKinds[k], all[k].bytes / 1048576.0, all[k].n);
            f << line;
            std::vector<std::pair<size_t, std::string>> order;
            for (const auto& [key, s] : by[k]) order.emplace_back(s.bytes, key);
            std::sort(order.rbegin(), order.rend());
            for (size_t i = 0; i < order.size() && i < 90; ++i) {
                snprintf(line, sizeof line, "%9.1f KB %7zu  ", order[i].first / 1024.0, by[k][order[i].second].n);
                f << line << order[i].second << "\n";
            }
        }
    }
};

// ---------------------------------------------------------------------------------------------- the frame loop

struct Pool { // the recording threads, started together
    std::vector<std::thread> th;
    std::vector<DWORD> tids;
    std::mutex m;
    std::condition_variable cv, done;
    std::vector<std::function<void()>> jobs;
    uint64_t round = 0;
    size_t left = 0;
    bool quit = false;
    explicit Pool(size_t n)
        : jobs(n)
    {
        tids.resize(n);
        for (size_t i = 0; i < n; ++i)
            th.emplace_back([this, i] {
                {
                    std::lock_guard l(m);
                    tids[i] = GetCurrentThreadId();
                }
                uint64_t seen = 0;
                for (;;) {
                    std::unique_lock l(m);
                    cv.wait(l, [&] { return quit || round != seen; });
                    if (quit) return;
                    seen = round;
                    auto job = jobs[i];
                    l.unlock();
                    if (job) job();
                    l.lock();
                    if (--left == 0) done.notify_one();
                }
            });
    }
    void Go()
    {
        std::unique_lock l(m);
        ++round;
        left = th.size();
        cv.notify_all();
        done.wait(l, [&] { return left == 0; });
    }
    ~Pool()
    {
        {
            std::lock_guard l(m);
            quit = true;
        }
        cv.notify_all();
        for (auto& t : th) t.join();
    }
};

// What a manager does while the game goes on, through the pipe of the engine.
static std::string AskEngine(const std::string& words)
{
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 2000 && pipe == INVALID_HANDLE_VALUE; ++i) { // it takes one client after the other
        if (i) Sleep(1);
        pipe = CreateFileW((L"\\\\.\\pipe\\XXMI.Control." + std::to_wstring(GetCurrentProcessId())).c_str(),
            GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    REQUIRE(pipe != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr));
    const std::string line = "xxmi/1 b " + words;
    std::string reply(1 << 18, 0);
    DWORD n = 0;
    REQUIRE(WriteFile(pipe, line.data(), (DWORD)line.size(), &n, nullptr) &&
        ReadFile(pipe, reply.data(), (DWORD)reply.size(), &n, nullptr));
    reply.resize(n);
    CloseHandle(pipe);
    return reply;
}

static void SwitchOutfits()
{
    const std::string all = AskEngine("pack");
    std::string on, off; // that are to be
    for (size_t at = 0; (at = all.find("\"index\":", at)) != all.npos; ++at) {
        const std::string row = all.substr(at, all.find('}', at) - at);
        if (row.find("Bench") == row.npos && row.find("Other") == row.npos) continue;
        std::string& to = row.find("\"enabled\":true") == row.npos ? on : off;
        to += (to.empty() ? "" : ",") + std::to_string(atoi(row.c_str() + 8));
    }
    const int generation = atoi(all.c_str() + all.find("\"generation\":") + 13);
    const std::string reply = AskEngine(on.empty() ? "pack disable " + std::to_string(generation) + " " + off
                                                   : "pack enable " + std::to_string(generation) + " " + on +
                (off.empty() ? "" : " disable " + off));
    if (reply.find("\"ok\":true") == reply.npos && reply.find("\"closing\"") == reply.npos) Die(reply.c_str(), 0, __LINE__);
}

static double Median(std::vector<double> v)
{
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + (ptrdiff_t)(v.size() / 2), v.end());
    return v[v.size() / 2];
}

static int Main()
{
    // The game's characters and textures, and the mods written for them.
    std::vector<CharacterData> game;
    std::vector<std::vector<Texture>> textures;
    for (int c = 0; c < g_opt.characters; ++c) {
        CharacterData d = BuildCharacter(10 + (uint32_t)c, 0.0f, false);
        Vary(d, (uint32_t)c);
        std::vector<Texture> ts;
        for (uint32_t t = 0; t < kComps * kCharTextures; ++t)
            ts.push_back(MakeTexture(256, (uint32_t)c * 100 + t + 1, (uint8_t)(200 - t * 4), (uint8_t)(90 + c * 50), (uint8_t)(t * 9)));
        game.push_back(std::move(d));
        textures.push_back(std::move(ts));
    }
    if (!g_opt.wwmi.empty()) {
        const fs::path mods = g_opt.wwmi / "Mods";
        fs::remove_all(mods);
        fs::create_directories(mods);
        for (int c = 0; c < g_opt.modded; ++c) {
            std::vector<uint32_t> hashes;
            for (const Texture& t : textures[(size_t)c]) hashes.push_back(t.hash);
            WriteMod(mods / ("Bench" + std::to_string(c)), game[(size_t)c], hashes, (uint32_t)c);
            if (!g_opt.outfits.empty() && !g_opt.alone)
                WriteMod(mods / ("Other" + std::to_string(c)), game[(size_t)c], hashes, 10 + (uint32_t)c);
        }
        if (!g_opt.outfits.empty()) {
            std::ofstream f(g_opt.wwmi / "mira-packs.ini");
            f << "[packs]\n";
            for (int c = 0; c < g_opt.modded; ++c) f << "off = Mods\\" << g_opt.outfits << c << "\n";
        }
        if (g_opt.skin_mod) {
            std::vector<uint32_t> hashes;
            for (const Texture& t : textures.back()) hashes.push_back(t.hash);
            WriteSkin(mods / "Skin", hashes, 50);
        }
        for (int c = 0; c < g_opt.idle_mods; ++c) {
            CharacterData d = BuildCharacter(200 + (uint32_t)c, 0.0f, false);
            Vary(d, 20 + (uint32_t)c);
            std::vector<uint32_t> hashes;
            for (uint32_t t = 0; t < 4; ++t) hashes.push_back(0xA0000000u + (uint32_t)c * 64 + t);
            WriteMod(mods / ("A_idle" + std::to_string(c)), d, hashes, 20 + (uint32_t)c);
        }
    }

    if (!g_opt.memory.empty()) {
        MemoryTally::Start();
        g_on_device = &MemoryTally::WatchDevice;
    }
    Renderer r;
    r.Init();
    r.Pipelines();
    r.Assets(game, textures);
    g_window = r.hwnd;
    AnswerImports();

    const int T = g_opt.threads;
    const int C = g_opt.char_threads;
    const size_t workers = (size_t)T + 3 + (size_t)(C - 1); // the further threads of the characters are the last ones
    Pool pool(workers);
    Sampler sampler;
    const bool sampling = !g_opt.sample.empty();
    ThreadNs(); // measures its rate
    std::vector<double> wall(workers);
    const auto timed = [&](size_t k, int over, const auto& record) {
        if (sampling) sampler.busy[k] = true;
        const double w = NowNs();
        const double a = ThreadNs();
        record();
        const double b = ThreadNs();
        wall[k] = (NowNs() - w) / (std::max)(1, over);
        if (sampling) sampler.busy[k] = false;
        return (b - a) / (std::max)(1, over);
    };
    if (sampling) {
        sampler.LoadMap();
        Sleep(50);
        sampler.tids = pool.tids;
        sampler.tids.push_back(GetCurrentThreadId());
        sampler.busy = std::vector<std::atomic<bool>>(sampler.tids.size());
        for (int k = 0; k < (int)workers; ++k)
            sampler.group.push_back(k < T ? kScene : k == T || k > T + 2 ? kChars : k == T + 1 ? kCompute : ::kUi);
        sampler.group.push_back(kPresent);
        sampler.th = std::thread([&] { sampler.Run(); });
    }
    std::vector<double> ns[kCategories];
    std::vector<double> frame_ms;
    std::vector<double> scene_walls; // the same as ns[kScene], waits and all
    std::vector<double> char_walls; // ... and as ns[kChars]
    std::vector<double> present_ms; // of every frame: the scripts are loaded in one of them
    std::vector<uint64_t> hashes;
    std::vector<std::string> answers(g_opt.asks.size());
    std::thread tool;
    const auto with_tool = [&](auto&& work) {
        if (tool.joinable()) tool.join();
        tool = std::thread(work);
    };
    std::vector<ComPtr<ID3D12Resource>> churn_old;
    ComPtr<ID3D12Heap> churn_heap;
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = (UINT64)(std::max)(1, g_opt.churn) * 2 * 65536;
    hd.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    CHECK(r.dev->CreateHeap(&hd, IID_PPV_ARGS(&churn_heap)));
    int char_draws = 0;
    const bool trace = GetEnvironmentVariableW(L"BENCH_TRACE", nullptr, 0) != 0;
    const int total = g_opt.warm + g_opt.frames;
    PROCESS_MEMORY_COUNTERS_EX pm{};
    for (int f = 0; f < total; ++f) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        g_frame = f;
        if (std::ranges::find(g_opt.switches, f) != g_opt.switches.end()) with_tool(SwitchOutfits);
        for (size_t i = 0; i < g_opt.asks.size(); ++i)
            if (g_opt.asks[i].first == f) with_tool([&, i] { answers[i] = AskEngine(g_opt.asks[i].second); });
        if (g_opt.skin_mod && f == 30) r.RenewSrvs();
        const UINT bi = r.swap->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> back;
        CHECK(r.swap->GetBuffer(bi, IID_PPV_ARGS(&back)));
        const D3D12_CPU_DESCRIPTOR_HANDLE back_rtv{ r.rtv->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)(4 + bi) * r.rtv_inc };
        std::vector<double> took(workers);
        const int per = g_opt.draws / T;
        for (int t = 0; t < T; ++t)
            pool.jobs[(size_t)t] = [&, t] {
                Recorder& rc = r.rec[(size_t)t];
                r.Begin(rc);
                took[(size_t)t] = timed((size_t)t, per, [&] { r.RecordScene(rc, t, f, per); });
                CHECK(rc.cl->Close());
            };
        const auto pass_list = [&](int pass) -> Recorder& { return r.rec[(size_t)(T + 3 + pass)]; };
        std::atomic<int> drawn{ 0 };
        Renderer::CharFrame shared; // what the threads of the characters' passes draw with
        if (C == 1)
            pool.jobs[(size_t)T] = [&] {
                Recorder& rc = r.rec[(size_t)T];
                r.Begin(rc);
                took[(size_t)T] = timed((size_t)T, 1, [&] {
                    r.BeginChars(rc, true);
                    const Renderer::CharFrame cf = r.PrepareChars(rc, f);
                    for (int pass = 0; pass < Renderer::kCharPasses; ++pass) drawn += r.RecordCharPass(rc, cf, pass);
                });
                CHECK(rc.cl->Close());
            };
        else {
            shared = r.PrepareChars(pass_list(0), f);
            for (int c = 0; c < C; ++c) {
                const size_t w = c ? (size_t)(T + 2 + c) : (size_t)T;
                pool.jobs[w] = [&, c, w] {
                    for (int pass = c; pass < Renderer::kCharPasses; pass += C) {
                        r.Begin(pass_list(pass));
                        r.BeginChars(pass_list(pass), pass == 0);
                    }
                    took[w] = timed(w, 1, [&] {
                        for (int pass = c; pass < Renderer::kCharPasses; pass += C)
                            drawn += r.RecordCharPass(pass_list(pass), shared, pass);
                    });
                    for (int pass = c; pass < Renderer::kCharPasses; pass += C) CHECK(pass_list(pass).cl->Close());
                };
            }
        }
        pool.jobs[(size_t)T + 1] = [&] {
            Recorder& rc = r.rec[(size_t)T + 1];
            r.Begin(rc, true);
            if (f == g_opt.rt_at) r.BuildAccel(rc.cl.Get());
            took[(size_t)T + 1] = timed((size_t)T + 1, g_opt.dispatches, [&] { r.RecordCompute(rc, f); });
            CHECK(rc.cl->Close());
        };
        constexpr int kUi = 150;
        pool.jobs[(size_t)T + 2] = [&] {
            Recorder& rc = r.rec[(size_t)T + 2];
            r.Begin(rc);
            took[(size_t)T + 2] = timed((size_t)T + 2, kUi, [&] { r.RecordUi(rc, f, kUi, back.Get(), back_rtv); });
            CHECK(rc.cl->Close());
        };
        const double t0 = NowNs();
        sampler.on = sampling && f >= g_opt.warm && !g_opt.sample_loads;
        pool.Go();
        sampler.on = false;
        char_draws = drawn;
        const double t1 = NowNs();
        const double c1 = ThreadNs();
        // What the game makes and frees while it streams: buffers with a view each.
        std::vector<ComPtr<ID3D12Resource>> churn_new;
        const uint32_t views = r.offline_at;
        for (int k = 0; k < g_opt.churn; ++k) {
            churn_new.emplace_back();
            const D3D12_RESOURCE_DESC cd = Renderer::BufDesc(4096);
            CHECK(r.dev->CreatePlacedResource(churn_heap.Get(), (UINT64)(k + (f & 1) * g_opt.churn) * 65536, &cd,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&churn_new.back())));
            D3D12_SHADER_RESOURCE_VIEW_DESC s{};
            s.Format = DXGI_FORMAT_R32_UINT;
            s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            s.Buffer.NumElements = 1024;
            r.dev->CreateShaderResourceView(churn_new.back().Get(), &s, r.Off(views + (uint32_t)k));
        }
        churn_old.swap(churn_new);
        churn_new.clear();
        const double c2 = ThreadNs();
        const double t2 = NowNs();
        std::vector<ID3D12CommandList*> ls;
        ls.push_back(r.rec[(size_t)T + 1].cl.Get());
        if (f < 4 || f % 16 == 0) // WARP takes tens of ms for them; the other frames' are recorded and dropped
            for (int t = 0; t < T; ++t) ls.push_back(r.rec[(size_t)t].cl.Get());
        if (C == 1) ls.push_back(r.rec[(size_t)T].cl.Get());
        for (int pass = 0; C > 1 && pass < Renderer::kCharPasses; ++pass) ls.push_back(pass_list(pass).cl.Get());
        ls.push_back(r.rec[(size_t)T + 2].cl.Get());
        const double t3 = NowNs();
        const double c3 = ThreadNs();
        r.queue->ExecuteCommandLists((UINT)ls.size(), ls.data());
        const double c4 = ThreadNs();
        const double t4 = NowNs();
        // Or only the presents that load the scripts, with --sample-loads.
        if (sampling) sampler.busy.back() = sampler.on = g_opt.sample_loads || f >= g_opt.warm;
        CHECK(r.swap->Present(0, 0));
        if (sampling) sampler.busy.back() = sampler.on = false;
        const double c5 = ThreadNs();
        const double t5 = NowNs();
        present_ms.push_back((t5 - t4) / 1e6);
        r.Wait();
        if (g_opt.hashes) hashes.push_back(r.TargetHash());
        if (f == total - 1 && !g_opt.back_image.empty()) r.SaveBack(g_opt.back_image, back.Get());
        if (trace && f % 20 == 0) fprintf(stderr, "frame %d: record %.2f churn %.2f execute %.2f present %.2f gpu %.2f ms\n", f, (t1 - t0) / 1e6, (t2 - t1) / 1e6, (t4 - t3) / 1e6, (t5 - t4) / 1e6, (NowNs() - t5) / 1e6);
        if (f < g_opt.warm) {
            if (f == 0 || f == g_opt.warm - 1) Sleep(200);
            continue;
        }
        double scene = 0;
        double scene_wall = 0;
        for (int t = 0; t < T; ++t) {
            scene += took[(size_t)t];
            scene_wall += wall[(size_t)t];
        }
        ns[kScene].push_back(scene / T);
        scene_walls.push_back(scene_wall / T);
        double chars = took[(size_t)T];
        double char_wall = wall[(size_t)T];
        for (size_t w = (size_t)T + 3; w < workers; ++w) {
            chars += took[w];
            char_wall += wall[w];
        }
        ns[kChars].push_back(chars / (std::max)(1, char_draws));
        char_walls.push_back(char_wall / (std::max)(1, char_draws));
        ns[kCompute].push_back(took[(size_t)T + 1]);
        ns[::kUi].push_back(took[(size_t)T + 2]);
        ns[kChurn].push_back((c2 - c1) / (std::max)(1, g_opt.churn));
        ns[kExecute].push_back(c4 - c3);
        ns[kPresent].push_back(c5 - c4);
        frame_ms.push_back((t1 - t0 + t2 - t1 + t5 - t3) / 1e6);
    }
    if (sampling) {
        sampler.stop = true;
        sampler.th.join();
        sampler.Write(g_opt.sample);
    }
    if (!g_opt.memory.empty()) MemoryTally::Write(g_opt.memory);
    const uint64_t hash = r.TargetHash();
    if (!g_opt.image.empty()) r.SaveImage(g_opt.image);
    pm.cb = sizeof pm;
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
    printf("{\"addon\":%s,\"image\":\"%016llx\",\"char_draws\":%d,\"private_mb\":%.1f,\"working_mb\":%.1f,\"frame_cpu_ms\":%.4f",
        GetModuleHandleW(L"wwmi_dx12.addon64") ? "true" : "false", (unsigned long long)hash, char_draws, (double)pm.PrivateUsage / 1048576.0,
        (double)pm.WorkingSetSize / 1048576.0, Median(frame_ms));
    for (int c = 0; c < kCategories; ++c) printf(",\"%s_ns\":%.1f", kCategoryNames[c], Median(ns[c]));
    printf(",\"scene_draw_wall_ns\":%.1f,\"char_draw_wall_ns\":%.1f", Median(scene_walls), Median(char_walls));
    std::vector<double> reloads;
    size_t until = present_ms.size();
    for (auto key = g_opt.keys.rbegin(); key != g_opt.keys.rend(); ++key) {
        const size_t from = (size_t)key->first;
        if (key->second != std::vector<int>{ VK_F10 } || from >= until) continue;
        reloads.push_back(*std::max_element(present_ms.begin() + from, present_ms.begin() + until));
        until = from;
    }
    if (!reloads.empty())
        printf(",\"load_ms\":%.1f,\"reload_ms\":%.1f",
            *std::max_element(present_ms.begin(), present_ms.begin() + until), Median(reloads));
    for (size_t f = 0; f < hashes.size(); ++f)
        printf("%s\"%016llx\"", f ? "," : ",\"hashes\":[", (unsigned long long)hashes[f]);
    if (!hashes.empty()) printf("]");
    for (size_t i = 0; i < answers.size(); ++i) // one that did not come in time is no answer
        printf("%s%s", i ? "," : ",\"answers\":[", answers[i].empty() ? "null" : answers[i].c_str());
    printf(answers.empty() ? "}\n" : "]}\n");
    fflush(stdout);
    if (tool.joinable()) tool.detach();
    return 0;
}

// On a processor with two kinds of cores, a thread that lands on the other kind takes a third longer.
static void StayOnFastCores()
{
    ULONG size = 0;
    GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
    std::vector<uint8_t> info(size);
    if (!size || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(info.data()), size, &size, GetCurrentProcess(), 0)) return;
    BYTE best = 0;
    std::vector<ULONG> ids;
    for (ULONG at = 0; at < size;) {
        const auto& s = *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(info.data() + at);
        at += s.Size;
        if (s.Type != CpuSetInformation || s.CpuSet.EfficiencyClass < best) continue;
        if (s.CpuSet.EfficiencyClass > best) ids.clear();
        best = s.CpuSet.EfficiencyClass;
        ids.push_back(s.CpuSet.Id);
    }
    SetProcessDefaultCpuSets(GetCurrentProcess(), ids.data(), (ULONG)ids.size());
}

int wmain(int argc, wchar_t** argv)
{
    StayOnFastCores();
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        const auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
        const auto num = [&] { return _wtoi(next().c_str()); };
        if (a == L"--wwmi") g_opt.wwmi = next();
        else if (a == L"--data") g_opt.data = next();
        else if (a == L"--warm") g_opt.warm = num();
        else if (a == L"--frames") g_opt.frames = num();
        else if (a == L"--threads") g_opt.threads = num();
        else if (a == L"--draws") g_opt.draws = num();
        else if (a == L"--dispatches") g_opt.dispatches = num();
        else if (a == L"--characters") g_opt.characters = num();
        else if (a == L"--modded") g_opt.modded = num();
        else if (a == L"--char-threads") g_opt.char_threads = std::clamp(num(), 1, (int)Renderer::kCharPasses);
        else if (a == L"--idle-mods") g_opt.idle_mods = num();
        else if (a == L"--idle-kb") g_opt.idle_kb = num();
        else if (a == L"--mod-kb") g_opt.mod_kb = num();
        else if (a == L"--show-from") g_opt.show_from = num();
        else if (a == L"--clock-rate") g_opt.clock_rate = num();
        else if (a == L"--churn") g_opt.churn = num();
        else if (a == L"--hide-from") g_opt.hide_from = num();
        else if (a == L"--skin-mod") g_opt.skin_mod = true;
        else if (a == L"--mod-texture") g_opt.mod_texture = num();
        else if (a == L"--twins") g_opt.twins = true;
        else if (a == L"--mod-levels") g_opt.mod_levels = next();
        else if (a == L"--zoom") g_opt.zoom = (float)_wtof(next().c_str());
        else if (a == L"--fade") g_opt.fade = true;
        else if (a == L"--rt-at") g_opt.rt_at = num();
        else if (a == L"--back-image") g_opt.back_image = fs::path(next()).string();
        else if (a == L"--keys") { // <frame>:<vk>+<vk>,<frame>:<vk>
            const std::wstring list = next();
            for (const wchar_t* p = list.c_str(); *p;) {
                wchar_t* end = nullptr;
                g_opt.keys.push_back({ (int)wcstol(p, &end, 10), {} });
                while (*end == L':' || *end == L'+') g_opt.keys.back().second.push_back((int)wcstol(end + 1, &end, 0));
                p = *end ? end + 1 : end;
            }
        }
        else if (a == L"--outfits") g_opt.outfits = fs::path(next()).string();
        else if (a == L"--switch") g_opt.switches.push_back(num());
        else if (a == L"--alone") g_opt.alone = true;
        else if (a == L"--hashes") g_opt.hashes = true;
        else if (a == L"--ask") { // <frame>:<words>, with + for each space
            const std::string what = fs::path(next()).string();
            std::string words = what.substr(what.find(':') + 1);
            std::ranges::replace(words, '+', ' ');
            g_opt.asks.push_back({ atoi(what.c_str()), words });
        }
        else if (a == L"--gpu") g_opt.gpu = true;
        else if (a == L"--morphs") g_opt.morphs = true;
        else if (a == L"--image") g_opt.image = fs::path(next()).string();
        else if (a == L"--sample") g_opt.sample = fs::path(next()).string();
        else if (a == L"--sample-loads") g_opt.sample_loads = true;
        else if (a == L"--memory") g_opt.memory = fs::path(next()).string();
        else if (a == L"--map") g_opt.map = next();
        else Die("unknown option", 0, __LINE__);
    }
    g_opt.modded = (std::min)(g_opt.modded, g_opt.characters);
    // The window goes on a desktop of its own: nothing shows on the user's.
    const HDESK desk = CreateDesktopW(L"WwmiFrameBench", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    REQUIRE(desk && SetThreadDesktop(desk));
    const int code = Main();
    fflush(stdout);
    // Everything measured: no need to wait for the runtimes' own teardown.
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    return code;
}
