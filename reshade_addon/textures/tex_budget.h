#pragma once
#include "tex_replace.h"
#include <atomic>
#include <chrono>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Every loaded mod texture at the size its mod's budget (A19) allows: the largest textures of a mod over it go down a
// level at a time, from the mips in their file or re-encoded on the graphics card; a raised budget brings them back.
// At every step but Original, the collector (tex_gc) decides below that ceiling, and which textures are let go.
// With tex_mips, what is left over goes to the smaller levels of textures on screen whose files have none.
#ifdef WWMI_DEBUG
// Debug pipe `texmem`: every loaded mod texture by mod, with its allocation and last use; `texmem <part of a mod name>`
// lists that mod's textures one by one. Safe off the present thread.
std::string TexMemListing(const std::string& filter);
#endif

class TexBudget : public TexReplace::Client {
public:
    void Tick(); // present thread, after the replacer's
    bool Owns(const std::wstring& fq_name) const override;
    void Swapped(const std::wstring& fq_name, ID3D12Resource* now) override;
    void Kept(const std::wstring& fq_name) override;
    void Held(const std::wstring& fq_name) override;
    void NoMips(const PortApi::LoadedTexture& t, bool poor) override;
    void Ended() override;
    struct Mips { // any thread
        unsigned made; // textures that got their smaller levels, ever
        unsigned now; // ... that have them
        uint64_t extra; // the bytes those take
        unsigned lowered; // of these, without their largest level or more
        uint64_t saved; // the bytes that saves
    };
    Mips MipsNow() const;

private:
    struct Stored { // as the mod's file holds it
        UINT64 width = 0;
        UINT height = 0;
        UINT16 mips = 0;
    };
    struct Lowered {
        Stored stored;
        unsigned level; // levels below the stored size
        ID3D12Resource* now; // what the [Resource] got; anything else there is at its stored size
        bool mipped = false; // it has the smaller levels too, which its file has not; planned: they are to be made
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    struct Tex;
    bool Due(std::chrono::steady_clock::time_point now);
    void Fit(bool only_mips); // ... levels and who goes are as they were decided last
    void MakeMips(std::vector<Tex>& texs, const std::vector<std::vector<size_t>>& mods_of,
        std::vector<uint64_t>& spare, std::vector<TexReplace::Order>& orders);
    void CountMips();

    std::unordered_map<std::wstring, Lowered> lowered_; // [Resource]s holding another copy than their file's
    std::unordered_map<std::wstring, Lowered> planned_; // what the pass under way asked for; level 0 = stored size
    std::unordered_map<std::wstring, Lowered>
        returning_; // this ini load's: let go of below their stored size, to load back at it
    std::unordered_map<std::wstring, std::wstring> mods_of_ns_; // this ini load's: namespace (lower case) -> mod
    std::unordered_set<std::wstring> kept_; // this ini load's: re-encodes refused, left at their size
    unsigned seen_gen_ = 0;
    int step_ = -1; // A19 as last seen
    unsigned loads_seen_ = 0;
    bool wanted_ = false;
    std::chrono::steady_clock::time_point step_moved_{};
    std::chrono::steady_clock::time_point loads_moved_{};
    std::chrono::steady_clock::time_point last_fit_{};
    std::unordered_set<std::wstring> no_mips_; // this ini load's, by [Resource]
    std::unordered_set<unsigned> poor_; // by content, for as long as the file is the same
    bool mips_ = false; // A56 as last seen
    bool mips_wanted_ = false; // ... and looked for at `mips_at_`
    size_t described_ = 0; // with A56: textures the store was told of, however they were loaded
    bool only_mips_ = false; // what is due now
    bool kept_over_ = false; // textures with levels may have stayed over the reload, until the time below
    std::chrono::steady_clock::time_point kept_until_{};
    std::chrono::steady_clock::time_point mips_at_{};
    std::atomic<unsigned> mips_made_{ 0 };
    std::atomic<unsigned> mips_now_{ 0 };
    std::atomic<unsigned> mips_lowered_{ 0 };
    std::atomic<uint64_t> mips_extra_{ 0 };
    std::atomic<uint64_t> mips_saved_{ 0 };
};
extern TexBudget g_tex_budget;
