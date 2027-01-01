// The smaller levels that mod textures without them get on the graphics card: what the encoder makes.
#include "mira_blocks.h"
#include "../../reshade_addon/addon/settings.h"
#include "../../reshade_addon/textures/tex_mips.h"
#include <chrono>

namespace {
std::shared_ptr<TexMips::Work> Ask(ID3D12Resource* src, ID3D12Resource* dst, unsigned first)
{
    auto work = std::make_shared<TexMips::Work>();
    work->src = src;
    work->dst = dst;
    work->first = first;
    g_tex_mips.Add(work);
    return work;
}

double Since(std::chrono::steady_clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

int Finish(Gpu& gpu, const TexMips::Work& work, double* longest = nullptr) // the frames it took, and what one cost
{
    for (int n = 1; n < 20000; ++n) {
        Frame(gpu);
        const auto t0 = std::chrono::steady_clock::now();
        g_tex_mips.Submit(gpu.device.Get(), gpu.queue.Get());
        g_tex_mips.Tick();
        if (longest) *longest = (std::max)(*longest, Since(t0));
        if (work.state != TexMips::State::Waiting) return n;
    }
    return -1;
}

struct Case {
    const char* name;
    unsigned w, h;
    DXGI_FORMAT format;
    unsigned first;
    Look look;
    double least; // dB, every level that is not small: no encoder puts an eighth of a texture into a block
};

void Encoder(Gpu& gpu)
{
    static const Case cases[] = {
        { "bc7", 1024, 1024, DXGI_FORMAT_BC7_UNORM, 0, Look::Picture, 30 },
        { "bc7 srgb", 1024, 512, kBc7Srgb, 0, Look::Picture, 30 },
        { "bc7 smooth", 512, 512, kBc7Srgb, 0, Look::Smooth, 37 },
        { "bc7 from 2", 1024, 1024, kBc7Srgb, 2, Look::Picture, 30 },
        { "bc7 odd", 1020, 684, kBc7Srgb, 0, Look::Picture, 30 },
        { "bc1", 512, 512, DXGI_FORMAT_BC1_UNORM_SRGB, 0, Look::Picture, 28 },
        { "bc3", 512, 512, DXGI_FORMAT_BC3_UNORM_SRGB, 0, Look::Picture, 28 },
        { "bc4", 512, 512, DXGI_FORMAT_BC4_UNORM, 0, Look::Picture, 36 },
        { "bc5", 512, 512, DXGI_FORMAT_BC5_UNORM, 1, Look::Picture, 36 },
        { "noise", 512, 512, kBc7Srgb, 0, Look::Noise, 0 },
    };
    for (const Case& c : cases) {
        const std::vector<uint8_t> file = Blocks(c.w, c.h, c.format, 3, c.look);
        const auto src = TextureOf(gpu, c.w, c.h, c.format, 1, &file);
        const unsigned levels = TexMips::Levels(c.w, c.h) - c.first;
        const auto dst = TextureOf(gpu, c.w >> c.first, c.h >> c.first, c.format, levels);
        const auto work = Ask(src.Get(), dst.Get(), c.first);
        CHECK(Finish(gpu, *work) > 0);
        CHECK(work->state == (c.look == Look::Noise ? TexMips::State::Poor : TexMips::State::Made));
        const auto made = LevelsOf(gpu, dst.Get());
        if (!c.first) CHECK(made[0] == file);
        const Picture whole = Decode(file, c.w, c.h, c.format);
        const int channels = c.format == DXGI_FORMAT_BC4_UNORM ? 1 : c.format == DXGI_FORMAT_BC5_UNORM ? 2 : 3;
        const bool clear = BlockBytes(c.format) == 16 && channels == 3;
        double wrong[2] = {}; // over all levels, and the blocks that are not of one colour
        unsigned detailed = 0;
        double worst[2] = { 99, 99 };
        for (unsigned k = c.first ? 0 : 1; k < levels; ++k) {
            const unsigned w = (std::max)(c.w >> (k + c.first), 1u);
            const unsigned h = (std::max)(c.h >> (k + c.first), 1u);
            const Picture is = Decode(made[k], w, h, c.format);
            const Picture be = Averaged(whole, w, h, IsSrgb(c.format));
            const double colour = Psnr(is, be, 0, channels);
            const double alpha = clear ? Psnr(is, be, 3) : 99;
            const double least = (std::min)(w, h) >= 64 ? c.least : (std::min)(c.least, 18.0);
            if (colour < least || alpha < least)
                printf("  %s, %ux%u: %.1f dB, %.1f dB\n", c.name, w, h, colour, alpha);
            CHECK(colour >= least && alpha >= least);
            if (w * h >= 128 * 128) {
                worst[0] = (std::min)(worst[0], colour);
                worst[1] = (std::min)(worst[1], alpha);
            }
            for (unsigned y = 0; y < h; y += 4)
                for (unsigned x = 0; x < w; x += 4) {
                    double sum[2] = {};
                    double range = 0;
                    for (int ch = 0; ch < (clear ? 4 : channels); ++ch) {
                        double low = 255;
                        double high = 0;
                        for (unsigned i = 0; i < 16; ++i) { // the last texels again beyond the edge, as the shader has it
                            const unsigned at_x = (std::min)(x + i % 4, w - 1);
                            const unsigned at_y = (std::min)(y + i / 4, h - 1);
                            const double v = std::round(be(at_x, at_y)[ch]);
                            low = (std::min)(low, v);
                            high = (std::max)(high, v);
                            sum[ch == 3] += (is(at_x, at_y)[ch] - v) * (is(at_x, at_y)[ch] - v);
                        }
                        range = (std::max)(range, high - low);
                    }
                    wrong[0] += sum[0];
                    wrong[1] += sum[1];
                    detailed += range > 2 || sum[0] + sum[1] > 64;
                }
        }
        const auto db = [&](double sum, int of) {
            return sum > 0 ? 10 * std::log10(255.0 * 255 * 16 * detailed * of / sum) : 99.0;
        };
        printf("  %-10s %4ux%-4u %2u levels: %.1f dB in colour, %.1f dB in alpha, and %.1f and %.1f for the worst one of 128 "
               "and more\n",
            c.name, c.w, c.h, levels, work->colour, work->alpha, worst[0], worst[1]);
        // Cards read the older formats a little differently from what the decoders here say.
        CHECK(std::abs(db(wrong[0], channels) - work->colour) < 1 && std::abs(db(wrong[1], 1) - work->alpha) < 1);
    }
}

void Speed(Gpu& gpu, bool hardware)
{
    for (const unsigned side : { 2048u, 4096u, 8192u }) {
        if (side == 8192 && !hardware) break;
        const std::vector<uint8_t> file = Blocks(side, side, kBc7Srgb, 5);
        const auto src = TextureOf(gpu, side, side, kBc7Srgb, 1, &file);
        for (const unsigned us : { 1000000u, 700u }) {
            if (us == 700 && !hardware) break;
            g_settings.tex_mips_us = us;
            const auto dst = TextureOf(gpu, side, side, kBc7Srgb, TexMips::Levels(side, side));
            const double at = g_tex_mips.CardMs();
            g_tex_mips.Reserve(gpu.device.Get(), src->GetDesc());
            double longest = 0;
            const int frames = Finish(gpu, *Ask(src.Get(), dst.Get(), 0), &longest);
            CHECK(frames > 0);
            printf("  %u: %.2f ms on the card in %d frames, at most %.2f ms of the processor in one\n", side,
                g_tex_mips.CardMs() - at, frames, longest);
        }
    }
}
} // namespace

void TestMips(bool hardware)
{
    Gpu gpu(hardware);
    Scripts(gpu, "mips", { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\n" } });
    Frame(gpu);
    CHECK(!g_tex_mips.Ready());
    g_tex_mips.Prepare(gpu.device.Get());
    for (int i = 0; i < 6000 && !g_tex_mips.Ready() && !g_tex_mips.Failed(); ++i) Sleep(10);
    REQUIRE(g_tex_mips.Ready());
    g_settings.tex_mips_us = 20000;
    Encoder(gpu);
    Speed(gpu, hardware);
    MiraDx12::Shutdown();
}
