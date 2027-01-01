#pragma once
// Block-compressed pictures for the tests: files of them, what is in a texture on the card, and what it shows. The
// decoders are for what TexMips.hlsl writes and what Blocks() below makes: of BC7, modes 5 and 6.
#include "mira.h"
#include <algorithm>
#include <array>
#include <cmath>

constexpr DXGI_FORMAT kBc7Srgb = DXGI_FORMAT_BC7_UNORM_SRGB;
using Texel = std::array<double, 4>; // 0 to 255, as stored
struct Picture {
    unsigned w = 0, h = 0;
    std::vector<Texel> at;
    Texel& operator()(unsigned x, unsigned y) { return at[(size_t)y * w + x]; }
    const Texel& operator()(unsigned x, unsigned y) const { return at[(size_t)y * w + x]; }
};

inline unsigned BlockBytes(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_BC1_UNORM || f == DXGI_FORMAT_BC1_UNORM_SRGB || f == DXGI_FORMAT_BC4_UNORM ? 8 : 16;
}
inline bool IsSrgb(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_BC7_UNORM_SRGB || f == DXGI_FORMAT_BC1_UNORM_SRGB || f == DXGI_FORMAT_BC3_UNORM_SRGB;
}

struct Rand {
    uint64_t s;
    unsigned operator()(unsigned below)
    {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return (unsigned)((s >> 33) % below);
    }
};

inline void PutBits(uint64_t out[2], unsigned& at, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; ++i, ++at) out[at >> 6] |= (v >> i & 1) << (at & 63);
}

enum class Look {
    Picture, // shapes, stripes and grain over slow changes of colour, as textures have
    Noise, // every block a colour of its own, which no smaller block can hold
    Smooth,
};

// One level of blocks. What they show is what the decoders below say.
inline std::vector<uint8_t> Blocks(unsigned w, unsigned h, DXGI_FORMAT f, unsigned seed, Look look = Look::Picture)
{
    const unsigned each = BlockBytes(f);
    const unsigned bx = (w + 3) / 4;
    const unsigned by = (h + 3) / 4;
    std::vector<uint8_t> out((size_t)bx * by * each);
    Rand rand{ seed * 7919ull + 1 };
    for (unsigned y = 0; y < by; ++y)
        for (unsigned x = 0; x < bx; ++x) {
            int c[2][4];
            const double u = (double)x / bx * 6.2831853;
            const double v = (double)y / by * 6.2831853;
            const bool shape = (x / 9 + y / 7 + seed) % 5 == 0 || (x + 2 * y) % 23 < 2;
            for (int ch = 0; ch < 4; ++ch) {
                double base = 128 + 70 * std::sin(u * (1 + ch % 2) + seed + ch) + 40 * std::cos(v * (2 - ch % 2) - ch);
                if (shape && look == Look::Picture) base = ch == 3 ? base : 250 - base * 0.8;
                const double spread = look == Look::Picture ? 24.0 + rand(20) : 4;
                for (int e = 0; e < 2; ++e) {
                    const double value = look == Look::Noise ? rand(256) : base + (e ? spread : -spread);
                    c[e][ch] = (int)std::clamp(value, 0.0, 255.0);
                }
            }
            uint64_t b[2] = {};
            unsigned at = 0;
            const unsigned grain = rand(1 << 16);
            const auto index = [&](unsigned i, unsigned n) {
                return ((i % 4 + i / 4 + (grain >> i & 1) * 2 + (grain >> 8 & 3)) * n / 10) % n;
            };
            const auto alpha = [&](int lo, int hi) { // BC4, its eight values
                if (lo == hi) hi ? --lo : ++hi;
                if (lo > hi) std::swap(lo, hi);
                PutBits(b, at, (uint64_t)hi, 8);
                PutBits(b, at, (uint64_t)lo, 8);
                for (unsigned i = 0; i < 16; ++i) PutBits(b, at, index(i, 8), 3);
            };
            const auto colours = [&] { // BC1, its four colours
                unsigned e[2];
                for (int k = 0; k < 2; ++k)
                    e[k] = (unsigned)(c[k][0] >> 3) << 11 | (unsigned)(c[k][1] >> 2) << 5 | (unsigned)c[k][2] >> 3;
                if (e[0] == e[1]) e[0] ? --e[1] : ++e[0];
                if (e[0] < e[1]) std::swap(e[0], e[1]);
                PutBits(b, at, e[0], 16);
                PutBits(b, at, e[1], 16);
                for (unsigned i = 0; i < 16; ++i) PutBits(b, at, index(i, 4), 2);
            };
            switch (f) {
            case DXGI_FORMAT_BC1_UNORM:
            case DXGI_FORMAT_BC1_UNORM_SRGB: colours(); break;
            case DXGI_FORMAT_BC3_UNORM:
            case DXGI_FORMAT_BC3_UNORM_SRGB:
                alpha(c[0][3], c[1][3]);
                colours();
                break;
            case DXGI_FORMAT_BC4_UNORM: alpha(c[0][0], c[1][0]); break;
            case DXGI_FORMAT_BC5_UNORM:
                alpha(c[0][0], c[1][0]);
                alpha(c[0][1], c[1][1]);
                break;
            default:
                PutBits(b, at, 0x40, 7);
                for (int ch = 0; ch < 4; ++ch)
                    for (int e = 0; e < 2; ++e) PutBits(b, at, (uint64_t)c[e][ch] >> 1, 7);
                PutBits(b, at, 2, 2);
                for (unsigned i = 0; i < 16; ++i) PutBits(b, at, i ? index(i, 16) : index(i, 16) & 7, i ? 4 : 3);
            }
            memcpy(&out[((size_t)y * bx + x) * each], b, each);
        }
    return out;
}

inline Picture Decode(const std::vector<uint8_t>& blocks, unsigned w, unsigned h, DXGI_FORMAT f)
{
    Picture p{ w, h, std::vector<Texel>((size_t)w * h) };
    const unsigned each = BlockBytes(f);
    const unsigned bx = (w + 3) / 4;
    for (unsigned y = 0; y < (h + 3) / 4; ++y)
        for (unsigned x = 0; x < bx; ++x) {
            uint64_t b[2] = {};
            memcpy(b, &blocks[((size_t)y * bx + x) * each], each);
            unsigned at = 0;
            const auto get = [&](unsigned n) {
                uint64_t v = 0;
                for (unsigned i = 0; i < n; ++i, ++at) v |= (b[at >> 6] >> (at & 63) & 1) << i;
                return (unsigned)v;
            };
            Texel t[16];
            for (Texel& e : t) e = { 0, 0, 0, 255 };
            const auto alpha = [&](int ch) {
                const double e0 = get(8);
                const double e1 = get(8);
                for (Texel& e : t) {
                    const unsigned i = get(3);
                    e[ch] = i < 2 ? (i ? e1 : e0)
                        : e0 > e1  ? ((8 - i) * e0 + (i - 1) * e1) / 7
                        : i < 6    ? ((6 - i) * e0 + (i - 1) * e1) / 5
                                   : i == 6 ? 0 : 255;
                }
            };
            const auto colours = [&](bool may_hole) {
                const unsigned e[2] = { get(16), get(16) };
                double c[4][4] = {};
                for (int k = 0; k < 2; ++k) {
                    const unsigned r = e[k] >> 11, g = e[k] >> 5 & 63, l = e[k] & 31;
                    c[k][0] = r << 3 | r >> 2;
                    c[k][1] = g << 2 | g >> 4;
                    c[k][2] = l << 3 | l >> 2;
                }
                const bool four = e[0] > e[1] || !may_hole;
                for (int ch = 0; ch < 3; ++ch) {
                    c[2][ch] = four ? (2 * c[0][ch] + c[1][ch]) / 3 : (c[0][ch] + c[1][ch]) / 2;
                    c[3][ch] = four ? (c[0][ch] + 2 * c[1][ch]) / 3 : 0;
                }
                for (Texel& o : t) {
                    const unsigned i = get(2);
                    for (int ch = 0; ch < 3; ++ch) o[ch] = c[i][ch];
                    if (!four && i == 3) o[3] = 0;
                }
            };
            switch (f) {
            case DXGI_FORMAT_BC1_UNORM:
            case DXGI_FORMAT_BC1_UNORM_SRGB: colours(true); break;
            case DXGI_FORMAT_BC3_UNORM:
            case DXGI_FORMAT_BC3_UNORM_SRGB:
                alpha(3);
                colours(false);
                break;
            case DXGI_FORMAT_BC4_UNORM: alpha(0); break;
            case DXGI_FORMAT_BC5_UNORM:
                alpha(0);
                alpha(1);
                break;
            default: {
                static constexpr int kWeight[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };
                const auto between = [](int from, int to, int weight) { return ((64 - weight) * from + weight * to + 32) >> 6; };
                unsigned mode = 0;
                while (mode < 8 && !get(1)) ++mode;
                if (mode == 5) {
                    static constexpr int kWeight2[4] = { 0, 21, 43, 64 };
                    const unsigned turned = get(2);
                    int e[2][4];
                    for (int ch = 0; ch < 4; ++ch)
                        for (int k = 0; k < 2; ++k) {
                            const unsigned q = get(ch < 3 ? 7 : 8);
                            e[k][ch] = (int)(ch < 3 ? q << 1 | q >> 6 : q);
                        }
                    for (int part = 0; part < 2; ++part)
                        for (unsigned i = 0; i < 16; ++i) {
                            const int weight = kWeight2[get(i ? 2 : 1)];
                            for (int ch = part * 3; ch < 3 + part; ++ch) t[i][ch] = between(e[0][ch], e[1][ch], weight);
                        }
                    if (turned)
                        for (Texel& o : t) std::swap(o[3], o[turned - 1]);
                    break;
                }
                if (mode != 6) { // nothing here makes it
                    for (Texel& e : t) e = { -999, -999, -999, -999 };
                    break;
                }
                int e[2][4];
                for (int ch = 0; ch < 4; ++ch)
                    for (int k = 0; k < 2; ++k) e[k][ch] = (int)get(7) * 2;
                for (int k = 0; k < 2; ++k)
                    for (int ch = 0, one = (int)get(1); ch < 4; ++ch) e[k][ch] += one;
                for (unsigned i = 0; i < 16; ++i) {
                    const int weight = kWeight[get(i ? 4 : 3)];
                    for (int ch = 0; ch < 4; ++ch)
                        t[i][ch] = between(e[0][ch], e[1][ch], weight);
                }
            }
            }
            for (unsigned i = 0; i < 16; ++i)
                if (x * 4 + i % 4 < w && y * 4 + i / 4 < h) p(x * 4 + i % 4, y * 4 + i / 4) = t[i];
        }
    return p;
}

inline double ToLight(double v)
{
    v /= 255;
    return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}
inline double FromLight(double v)
{
    return 255 * (v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - 0.055);
}

// The picture at another size, every texel the average of the area it covers; of the light, for sRGB.
inline Picture Averaged(const Picture& p, unsigned w, unsigned h, bool srgb)
{
    static const auto s_light = [] { // what decoders give is whole numbers, but for a few of BC1's and BC4's
        std::array<double, 256> t{};
        for (int i = 0; i < 256; ++i) t[i] = ToLight(i);
        return t;
    }();
    std::vector<Texel> light = p.at;
    if (srgb)
        for (Texel& t : light)
            for (int ch = 0; ch < 3; ++ch) {
                const double whole = std::floor(t[ch]);
                t[ch] = whole == t[ch] && whole >= 0 && whole < 256 ? s_light[(size_t)whole] : ToLight(t[ch]);
            }
    const auto shrink = [](const std::vector<Texel>& in, unsigned from, unsigned to, unsigned rows) { // and turns
        std::vector<Texel> out((size_t)to * rows);
        const double step = (double)from / to;
        for (unsigned y = 0; y < rows; ++y)
            for (unsigned x = 0; x < to; ++x) {
                Texel sum{};
                for (unsigned s = (unsigned)(x * step); s < from && s < (x + 1) * step; ++s) {
                    const double part = (std::min)((x + 1) * step, s + 1.0) - (std::max)(x * step, (double)s);
                    if (part > 0)
                        for (int ch = 0; ch < 4; ++ch) sum[ch] += in[(size_t)y * from + s][ch] * part;
                }
                for (int ch = 0; ch < 4; ++ch) out[(size_t)x * rows + y][ch] = sum[ch] / step;
            }
        return out;
    };
    Picture out{ w, h, shrink(shrink(light, p.w, w, p.h), p.h, h, w) };
    if (srgb)
        for (Texel& t : out.at)
            for (int ch = 0; ch < 3; ++ch) t[ch] = FromLight(t[ch]);
    return out;
}

inline double Psnr(const Picture& a, const Picture& b, int from = 0, int to = 4) // over these channels
{
    double sum = 0;
    for (size_t i = 0; i < a.at.size(); ++i)
        for (int ch = from; ch < to; ++ch) sum += (a.at[i][ch] - b.at[i][ch]) * (a.at[i][ch] - b.at[i][ch]);
    return sum > 0 ? 10 * std::log10(255.0 * 255 * (to - from) * (double)a.at.size() / sum) : 99;
}

// Its levels' blocks, as a file holds them.
inline std::vector<std::vector<uint8_t>> LevelsOf(Gpu& gpu, ID3D12Resource* texture)
{
    const D3D12_RESOURCE_DESC rd = texture->GetDesc();
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> at(rd.MipLevels);
    std::vector<UINT> rows(rd.MipLevels);
    std::vector<UINT64> row(rd.MipLevels);
    UINT64 bytes = 0;
    gpu.device->GetCopyableFootprints(&rd, 0, rd.MipLevels, 0, at.data(), rows.data(), row.data(), &bytes);
    const auto back = gpu.Buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    gpu.Begin();
    for (UINT k = 0; k < rd.MipLevels; ++k) {
        D3D12_TEXTURE_COPY_LOCATION from{ texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        from.SubresourceIndex = k;
        D3D12_TEXTURE_COPY_LOCATION to{ back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
        to.PlacedFootprint = at[k];
        gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    gpu.Submit();
    const uint8_t* p = nullptr;
    REQUIRE(SUCCEEDED(back->Map(0, nullptr, (void**)&p)));
    std::vector<std::vector<uint8_t>> out(rd.MipLevels);
    for (UINT k = 0; k < rd.MipLevels; ++k)
        for (UINT y = 0; y < rows[k]; ++y) {
            const uint8_t* const line = p + at[k].Offset + (size_t)y * at[k].Footprint.RowPitch;
            out[k].insert(out[k].end(), line, line + row[k]);
        }
    back->Unmap(0, nullptr);
    return out;
}

// On the card, at rest.
inline ComPtr<ID3D12Resource> TextureOf(Gpu& gpu, unsigned w, unsigned h, DXGI_FORMAT f, unsigned levels,
    const std::vector<uint8_t>* first = nullptr)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = rd.SampleDesc.Count = 1;
    rd.MipLevels = (UINT16)levels;
    rd.Format = f;
    ComPtr<ID3D12Resource> out;
    REQUIRE(SUCCEEDED(gpu.device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out))));
    if (!first) return out;
    D3D12_TEXTURE_COPY_LOCATION from{};
    UINT rows = 0;
    UINT64 row = 0;
    UINT64 bytes = 0;
    gpu.device->GetCopyableFootprints(&rd, 0, 1, 0, &from.PlacedFootprint, &rows, &row, &bytes);
    const auto up = gpu.Buffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* p = nullptr;
    REQUIRE(SUCCEEDED(up->Map(0, nullptr, (void**)&p)));
    for (UINT y = 0; y < rows; ++y)
        memcpy(p + (size_t)y * from.PlacedFootprint.Footprint.RowPitch, first->data() + y * row, row);
    up->Unmap(0, nullptr);
    from.pResource = up.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    const D3D12_TEXTURE_COPY_LOCATION to{ out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = { out.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COPY_DEST };
    gpu.Begin();
    gpu.list->ResourceBarrier(1, &b);
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    gpu.list->ResourceBarrier(1, &b);
    gpu.Submit();
    return out;
}

// A .dds of these levels.
inline std::string DdsOf(unsigned w, unsigned h, DXGI_FORMAT f, const std::vector<std::vector<uint8_t>>& levels)
{
    uint32_t head[37] = { 0x20534444, 124, 0x2100f, h, w, 0, 0, (uint32_t)levels.size() };
    head[19] = 32;
    head[20] = 4;
    head[21] = 0x30315844; // DX10
    head[27] = 0x401008;
    head[32] = f;
    head[33] = 3;
    head[35] = 1;
    std::string out(reinterpret_cast<const char*>(head), sizeof head);
    for (const auto& l : levels) out.append(reinterpret_cast<const char*>(l.data()), l.size());
    return out;
}
