// The smaller levels that mod textures without them get on the graphics card (tex_mips): what the encoder makes, and how
// the textures of a Mod get them, keep them, lose them and come back.
#include "mira_blocks.h"
#include "mira_table.h"
#include "../../reshade_addon/addon/settings.h"
#include "../../reshade_addon/migoto/dx12_wrap.h"
#include "../../reshade_addon/textures/mod_texture_store.h"
#include "../../reshade_addon/textures/tex_budget.h"
#include "../../reshade_addon/textures/tex_defer.h"
#include "../../reshade_addon/textures/tex_gc.h"
#include "../../reshade_addon/textures/tex_mips.h"
#include "../../reshade_addon/textures/tex_replace.h"
#include "../../reshade_addon/textures/tex_toggles.h"
#include <chrono>
#include <cstdlib>
#include <map>
#include <utility>

namespace MigotoPort {
void FlushPendingUploads(ID3D12GraphicsCommandList* cl);
}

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

// ---- the textures of Mods ----

ID3D12Resource* Of(const char* name) // what [Resource<name>] holds; asks for nothing
{
    static std::map<std::wstring, ID3D12Resource*> s_held;
    s_held.clear();
    PortApi::ForEachCustomResource(
        [](const wchar_t* fq, const wchar_t*, int, bool, ID3D12Resource* res, void*) {
            if (res) s_held[fq] = res;
        },
        nullptr);
    const auto at = s_held.find(L"resource\\" + std::wstring(name, name + strlen(name)));
    return at == s_held.end() ? nullptr : at->second;
}
unsigned LevelsIn(const char* name)
{
    ID3D12Resource* const res = Of(name);
    return res ? res->GetDesc().MipLevels : 0;
}

using Drawn = std::vector<const char*>; // "<Mod>\\<texture>", each bound to a draw by its section

void Step(Gpu& gpu, const Drawn& drawn)
{
    gpu.Begin();
    MigotoPort::FlushPendingUploads(gpu.list.Get());
    gpu.Submit();
    Frame(gpu);
    for (const char* const d : drawn) {
        const std::string name = d;
        const size_t cut = name.find('\\');
        const std::wstring ns(name.begin(), name.begin() + cut);
        const std::wstring part(name.begin() + cut + 1, name.end());
        auto info = PortApi::ModDraw{ true, 300, 0, 0, 1, 0, true }.Info();
        REQUIRE(PortApi::RunSectionByName(Section(ns.c_str(), part.c_str()).c_str(), &info));
        PortApi::RunPendingPost();
    }
    {
        const ModSetStepScope set_scope; // as ModTexturesLoad::Tick
        static unsigned s_shared = 0;
        const size_t described = g_mod_textures.Resources().size();
        const unsigned shared = g_tex_defer.Shared();
        g_mod_textures.SubstantiateWclResources();
        if (g_mod_textures.Resources().size() > described || shared != s_shared) {
            s_shared = shared;
            g_tex_place.ApplyQueued();
            g_tex_place.RetryMissed("new mod textures described");
        }
    }
    g_tex_replace.Tick(gpu.queue.Get());
    g_tex_budget.Tick();
    g_tex_encoder.Tick();
    g_tex_mips.Tick();
}

template <typename Until> bool Run(Gpu& gpu, double seconds, const Drawn& drawn, Until&& until)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    for (;;) {
        Step(gpu, drawn);
        if (until()) return true;
        if (std::chrono::steady_clock::now() > end) return false;
        Sleep(4);
    }
}
bool Settled()
{
    return !g_tex_defer.Loading() && !g_tex_replace.Busy();
}

void Put(const std::filesystem::path& file, const std::string& bytes)
{
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

struct File {
    unsigned side;
    std::vector<uint8_t> blocks;
    std::vector<Picture> levels; // what it is to show from the second on, down to 128
};

// What [Resource<name>] holds is the file's largest level from `first` on, and every smaller one near its average.
bool Shows(Gpu& gpu, const char* name, const File& file, unsigned first)
{
    ID3D12Resource* const res = Of(name);
    if (!res || res->GetDesc().Width != file.side >> first) return false;
    const auto levels = LevelsOf(gpu, res);
    bool ok = levels.size() == TexMips::Levels(file.side, file.side) - first && (first || levels[0] == file.blocks);
    for (unsigned k = first ? 0 : 1; ok && first + k <= file.levels.size(); ++k) {
        const unsigned side = file.side >> (first + k);
        const double db = Psnr(Decode(levels[k], side, side, kBc7Srgb), file.levels[first + k - 1]);
        if (db < 30) printf("  %s, level %u: %.1f dB\n", name, k, db);
        ok = db >= 30;
    }
    return ok;
}

// Everything at once, in the midst of making levels, which takes many frames here: switched off and on, the inis loaded
// again, memory short, characters gone. Then all is as it would have been, and nothing else is left.
void Churn(Gpu& gpu, const Drawn& all)
{
    const Drawn sets[] = { all, { "one\\b" }, { "two\\own", "two\\noise", "two\\c" }, {} };
    const unsigned us = std::exchange(g_settings.tex_mips_us, 4000u);
    const char* const seed = std::getenv("MIRA_SEED"); // another order of events, to look for more
    Rand rand{ seed ? std::strtoull(seed, nullptr, 10) : 4711 };
    size_t set = 0;
    unsigned did[4] = {};
    const auto t0 = std::chrono::steady_clock::now();
    double next[3] = { 300, 700, 800 }; // when the next set is drawn, the setting changes, the inis are loaded again
    for (double now = 0; now < 13000; now = Since(t0)) {
        if (now > next[0]) {
            set = rand(10) < 8 ? 0 : rand(4);
            next[0] = now + 100 + rand(500);
        }
        if (now > next[1]) {
            g_settings.tex_mips = ++did[0] % 2 == 0;
            next[1] = now + (g_settings.tex_mips ? 900 + rand(2000) : rand(200));
        }
        if (now > next[2]) {
            ++did[1];
            Reload(gpu);
            next[2] = now + 500 + rand(1700);
        }
        g_settings.tex_vram_cap_mb = now > 8000 && now < 8700; // after which there are none for three seconds
        did[2] += g_tex_gc.Tight();
        did[3] += g_tex_replace.Busy();
        Step(gpu, sets[set]);
        Sleep(2);
    }
    g_settings.tex_mips = true;
    g_settings.tex_vram_cap_mb = 0;
    g_settings.tex_mips_us = us;
    printf("  churn: %u times on or off, %u reloads, %u frames short of memory, %u with something under way, %u textures "
           "got their levels\n",
        did[0], did[1], did[2], did[3], g_tex_budget.MipsNow().made);
    CHECK(Run(gpu, 40, all, [&] { return LevelsIn("one\\a") == 12 && LevelsIn("two\\own") == 11 && Settled(); }));
    CHECK(Of("one\\a") == Of("two\\c") && LevelsIn("two\\written") == 1 && g_tex_budget.MipsNow().now == 2);
    unsigned stamped = 0;
    unsigned lost = 0; // with a texture that is gone
    g_descriptors.ForEachStamped([&](uint64_t, uint64_t, bool, uint32_t, FlatHeapMap::Slot* slot) {
        ID3D12Resource* const mod = slot->swapped.load();
        stamped += mod != nullptr;
        lost += mod && g_mod_textures.IndexOf(mod) < 0;
    });
    CHECK(stamped && !lost);
}

void Textures(Gpu& gpu, const std::filesystem::path& root)
{
    const auto file = [](unsigned side, unsigned seed) {
        File f{ side, Blocks(side, side, kBc7Srgb, seed) };
        const Picture whole = Decode(f.blocks, side, side, kBc7Srgb);
        for (unsigned s = side / 2; s >= 128; s /= 2) f.levels.push_back(Averaged(whole, s, s, true));
        return f;
    };
    const auto dds = [](const File& f) { return DdsOf(f.side, f.side, kBc7Srgb, { f.blocks }); };
    const File a = file(2048, 1);
    const File own = file(1024, 2);
    Put(root / "Mods/one/a.dds", dds(a));
    Put(root / "Mods/one/b.dds", dds(a));
    Put(root / "Mods/two/c.dds", dds(a));
    Put(root / "Mods/two/own.dds", dds(own));
    Put(root / "Mods/two/noise.dds", DdsOf(512, 512, kBc7Srgb, { Blocks(512, 512, kBc7Srgb, 3, Look::Noise) }));
    Put(root / "Mods/two/icon.dds", DdsOf(128, 128, kBc7Srgb, { Blocks(128, 128, kBc7Srgb, 4) }));
    Put(root / "Mods/two/two.dds",
        DdsOf(512, 512, kBc7Srgb, { Blocks(512, 512, kBc7Srgb, 5), Blocks(256, 256, kBc7Srgb, 6) }));
    Put(root / "Mods/two/written.dds", dds(own));
    Put(root / "Mods/two/ramp.dds", DdsOf(512, 256, kBc7Srgb, { Blocks(512, 256, kBc7Srgb, 7) }));
    g_settings.background_loading = true;
    g_settings.tex_mod_budget = kTexBudgetBalanced;
    g_settings.tex_watch_ms = 200;
    g_tex_defer.Start();
    for (int i = 0; i < 3; ++i) Frame(gpu); // the Mods are read

    const Drawn all{ "one\\a", "one\\b", "two\\c", "two\\own", "two\\noise", "two\\icon", "two\\two", "two\\written",
        "two\\ramp" };
    const Drawn b{ "one\\b" };
    const auto loaded = [&] {
        for (const char* const name : all)
            if (!Of(name)) return false;
        return Settled();
    };
    // Off: nothing is made, and nothing is made ready for it.
    REQUIRE(Run(gpu, 20, all, loaded));
    // Two stand for textures in a table of the game's: one of several levels, and one of a single level, as a ramp is.
    Table table(gpu);
    const auto place = [&](uint32_t slot, uint32_t hash, uint32_t levels) {
        ID3D12Resource* const game = table.Texture(hash);
        const uint64_t handle = reinterpret_cast<uint64_t>(game);
        g_tex_identity.Insert(handle, { 64, 64, (uint32_t)game->GetDesc().Format, levels, 1, true });
        g_tex_identity.SetHash(handle, hash);
        table.Write(slot, game);
    };
    place(0, 0x22220012, 7);
    place(1, 0x22220013, 1);
    const auto placed = [&](uint32_t slot, const char* name) { return table.Holds(slot, g_mod_textures.IndexOf(Of(name))); };
    CHECK(placed(0, "two\\own") && placed(1, "two\\ramp"));
    CHECK(!Run(gpu, 1.5, all, [] { return g_tex_replace.Busy(); }));
    CHECK(LevelsIn("one\\a") == 1 && LevelsIn("two\\own") == 1 && !g_tex_mips.Ready() && !g_tex_budget.MipsNow().made);

    // On: every level, once for the three that share a file; the largest stays as it is.
    int gone = 0;
    Watch(Of("one\\a"), &gone);
    g_settings.tex_mips = true;
    const bool came = Run(gpu, 20, all, [&] { return LevelsIn("one\\a") == 12 && LevelsIn("two\\own") == 11 && Settled(); });
    if (!came) { // no room that Windows would give, or a computer too busy to draw a few frames a second
        const TexGc::Reading& r = g_tex_gc.Now();
        printf("  %u and %u levels; of %llu MB for the process %llu are in use, and %llu MB are free for levels\n",
            LevelsIn("one\\a"), LevelsIn("two\\own"), r.budget >> 20, r.used >> 20, g_tex_gc.RoomForMips() >> 20);
    }
    REQUIRE(came);
    CHECK(!Run(gpu, 0.5, all, [] { return false; }));
    CHECK(Of("one\\a") == Of("one\\b") && Of("one\\a") == Of("two\\c") && gone == 1);
    CHECK(Shows(gpu, "one\\a", a, 0) && Shows(gpu, "two\\own", own, 0));
    TexBudget::Mips mips = g_tex_budget.MipsNow();
    CHECK(mips.made == 2 && mips.now == 2 && !mips.lowered);
    CHECK(mips.extra > (2048 * 2048 + 1024 * 1024) * 0.33 && mips.extra < (2048 * 2048 + 1024 * 1024) * 0.37);
    const PortApi::SharedTextureTotals same = PortApi::SharedTexturesNow();
    CHECK(same.sections == 3 && same.textures == 1 && same.saved > 2 * 2048 * 2048 * 1.33);
    // Not for one that comes out poor, is small, has levels in its file or holds what a script put there.
    CHECK(LevelsIn("two\\noise") == 1 && LevelsIn("two\\icon") == 1 && LevelsIn("two\\two") == 2);
    CHECK(LevelsIn("two\\written") == 1);
    // The table has the new texture, and the ramp is left alone.
    CHECK(placed(0, "two\\own") && placed(1, "two\\ramp") && LevelsIn("two\\ramp") == 1);

    Churn(gpu, all);
    CHECK(Shows(gpu, "one\\a", a, 0) && Shows(gpu, "two\\own", own, 0));

    // F10: they stay, and nothing is made again. One whose file is another one now is made for that.
    const uint64_t blocks = g_tex_mips.Blocks();
    ID3D12Resource* const before = Of("one\\a");
    const unsigned shared = g_tex_defer.Shared();
    Reload(gpu);
    CHECK(table.Game(0)); // the new inis may want another one there
    CHECK(Run(gpu, 20, all, loaded));
    CHECK(!Run(gpu, 1.5, all, [] { return false; }));
    CHECK(placed(0, "two\\own") && placed(1, "two\\ramp"));
    CHECK(Of("one\\a") == before && Of("one\\b") == before && Of("two\\c") == before && g_tex_defer.Shared() >= shared + 4);
    CHECK(LevelsIn("two\\own") == 11 && g_tex_mips.Blocks() == blocks && g_tex_budget.MipsNow().now == 2);
    const File other = file(1024, 9);
    Put(root / "Mods/two/own.dds", dds(other));
    Reload(gpu);
    CHECK(Run(gpu, 20, all, [&] { return LevelsIn("two\\own") == 11 && LevelsIn("one\\a") == 12 && Settled(); }));
    CHECK(Of("one\\a") == before && Shows(gpu, "two\\own", other, 0) && g_tex_mips.Blocks() > blocks);
    // Nor do they stay for a Mod that has gone, with the game's textures that it replaced.
    for (uint32_t slot = 0; slot < 2; ++slot) {
        g_tex_identity.SetHash(reinterpret_cast<uint64_t>(table.textures[slot].Get()), 0x99990000 + slot);
        table.Write(slot, table.textures[slot].Get());
    }
    gone = 0;
    Watch(Of("two\\own"), &gone);
    Reload(gpu);
    CHECK(Run(gpu, 14, b, [&] { return gone == 1; }));
    REQUIRE(Of("one\\b") == before); // looked into below

    // Short of memory, what is off the screen goes, and what is on it loses its largest level: nothing is encoded.
    const std::vector<std::vector<uint8_t>> full = LevelsOf(gpu, before);
    const uint64_t done = g_tex_mips.Blocks();
    gone = 0;
    Watch(before, &gone);
    g_settings.tex_vram_cap_mb = 1;
    CHECK(Run(gpu, 10, b, [&] { return gone == 1; }));
    CHECK(LevelsIn("one\\b") == 11 && Of("one\\a") == nullptr);
    CHECK(LevelsOf(gpu, Of("one\\b")) == std::vector(full.begin() + 1, full.end()) && g_tex_mips.Blocks() == done);
    mips = g_tex_budget.MipsNow();
    CHECK(mips.now == 1 && mips.lowered == 1 && mips.saved >= 2048 * 2048);
    // With room for it again, all of them at once from the file.
    Watch(Of("one\\b"), &gone);
    g_settings.tex_vram_cap_mb = 0;
    REQUIRE(Run(gpu, 20, b, [&] { return gone == 2; }));
    CHECK(Shows(gpu, "one\\b", a, 0));
    // Out of sight under a small cap it goes altogether.
    Watch(Of("one\\b"), &gone);
    g_settings.tex_vram_cap_mb = 1;
    CHECK(Run(gpu, 10, {}, [&] { return gone == 3; }));
    CHECK(!Of("one\\b") && !g_tex_budget.MipsNow().now);
    g_settings.tex_vram_cap_mb = 0;
    CHECK(Run(gpu, 10, b, [] { return Of("one\\b") && Settled(); }));
}

// Budgets in which the levels are what does not fit.
void Budgets(Gpu& gpu, const std::filesystem::path& root)
{
    std::string text = "namespace = one\n";
    Drawn big;
    static std::string names[6];
    for (int i = 0; i < 6; ++i) {
        const std::string n = "big" + std::to_string(i);
        Put(root / ("Mods/one/" + n + ".dds"), DdsOf(4096, 4096, kBc7Srgb, { Blocks(4096, 4096, kBc7Srgb, 50 + i, Look::Smooth) }));
        text += "[TextureOverride" + n + "]\nhash = 3333000" + std::to_string(i) + "\nps-t5 = Resource" + n +
            "\nps-t5 = null\n[Resource" + n + "]\nfilename = " + n + ".dds\n";
        names[i] = "one\\" + n;
        big.push_back(names[i].c_str());
    }
    Put(root / "Mods/one/mod.ini", text);
    const auto with = [&](unsigned levels) {
        unsigned n = 0;
        for (const char* const name : big) n += LevelsIn(name) == levels && Of(name)->GetDesc().Width == 4096;
        return n;
    };
    // 128 MB a Mod: 96 for the textures as they are, and no more levels than the rest holds. None gets smaller for them.
    g_settings.tex_mod_budget = kTexBudgetFirstSize + 3;
    Reload(gpu);
    CHECK(Run(gpu, 50, big, [&] { return with(13) == 5 && Settled(); }));
    CHECK(!Run(gpu, 2, big, [&] { return with(13) != 5 || with(1) != 1; }));
    // The card as full as with four of them: the levels go, and all textures stay as sharp as they were.
    g_settings.tex_mod_budget = 2; // Mods first
    const uint64_t done = g_tex_mips.Blocks();
    const TexGc::Reading& r = g_tex_gc.Now();
    for (int i = 0; i < 400 && with(1) < 4; ++i) {
        g_settings.tex_vram_cap_mb = (unsigned)((double)(r.game_now >> 20) / 0.925 + 110 / 0.925); // 110 MB for textures
        Step(gpu, big);
        Sleep(15);
    }
    CHECK(with(1) >= 3 && with(1) + with(13) == 6 && g_tex_mips.Blocks() == done);
    printf("  %u of 6 keep their levels in 110 MB\n", with(13));
    // Without a budget nothing gets smaller, and the levels made here still go when memory is short.
    g_settings.tex_mod_budget = 0;
    g_settings.tex_vram_cap_mb = 0;
    CHECK(Run(gpu, 30, big, [&] { return with(13) == 6 && Settled(); }));
    g_settings.tex_vram_cap_mb = 1;
    CHECK(Run(gpu, 10, big, [&] { return with(1) == 6 && Settled(); }));
    g_settings.tex_vram_cap_mb = 0;
    CHECK(Run(gpu, 30, big, [&] { return with(13) == 6 && Settled(); }));
    // Off: the textures are as their files have them.
    g_settings.tex_mips = false;
    CHECK(Run(gpu, 10, big, [&] { return with(1) == 6 && Settled(); }));
    CHECK(!g_tex_budget.MipsNow().now && !g_tex_budget.MipsNow().extra);
    CHECK(LevelsOf(gpu, Of("one\\big0"))[0] == Blocks(4096, 4096, kBc7Srgb, 50, Look::Smooth));
}
} // namespace

void TestMips(bool hardware)
{
    Gpu gpu(hardware);
    const auto root = Scripts(gpu, "mips",
        { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\nconfig_initialization_delay = 0\n"
                        "[Include]\ninclude_recursive = Mods\n" },
            { "Mods/one/mod.ini", R"(namespace = one
[TextureOverrideA]
hash = 11110001
ps-t5 = ResourceA
ps-t5 = null
[TextureOverrideB]
hash = 11110002
ps-t5 = ResourceB
ps-t5 = null
[ResourceA]
filename = a.dds
[ResourceB]
filename = b.dds
)" },
            { "Mods/two/mod.ini", R"(namespace = two
[TextureOverrideC]
hash = 22220001
ps-t5 = ResourceC
ps-t5 = null
[TextureOverrideOwn]
hash = 22220002
ps-t5 = ResourceOwn
ps-t5 = null
[TextureOverrideNoise]
hash = 22220003
ps-t5 = ResourceNoise
ps-t5 = null
[TextureOverrideIcon]
hash = 22220004
ps-t5 = ResourceIcon
ps-t5 = null
[TextureOverrideTwo]
hash = 22220005
ps-t5 = ResourceTwo
ps-t5 = null
[TextureOverrideWritten]
hash = 22220006
ps-t5 = ResourceWritten
ps-t5 = null
[TextureOverrideRamp]
hash = 22220007
ps-t5 = ResourceRamp
ps-t5 = null
[TextureOverrideOwnPlaced]
hash = 22220012
this = ResourceOwn
[TextureOverrideRampPlaced]
hash = 22220013
this = ResourceRamp
[CommandListWrite]
ResourceWritten = copy ResourceOwn
[ResourceC]
filename = c.dds
[ResourceOwn]
filename = own.dds
[ResourceNoise]
filename = noise.dds
[ResourceIcon]
filename = icon.dds
[ResourceTwo]
filename = two.dds
[ResourceWritten]
filename = written.dds
[ResourceRamp]
filename = ramp.dds
)" } });
    FakeApi fake(gpu.device.Get());
    g_mod_textures.Init(fake.Device());
    g_mod_textures.LoadTextureOverrides();
    g_settings.tex_mips_us = 20000;
    Textures(gpu, root);
    Budgets(gpu, root);
    Encoder(gpu);
    Speed(gpu, hardware);
    g_tex_defer.Stop();
    g_tex_replace.Stop();
    g_tex_gc.Stop();
    MiraDx12::Shutdown();
}
