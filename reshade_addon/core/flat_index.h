#pragma once
#include <bit>
#include <cstdint>
#include <vector>

// Small numbers (none below 0) by 64-bit keys, filled at once and then only asked, most often for a key that is not in
// it: that takes one look at one place.
class FlatIndex {
public:
    template <class Map> void Fill(const Map& from)
    {
        at_.assign(std::bit_ceil(from.size() * 2 + 1), {});
        for (const auto& [key, value] : from) at_[PlaceOf(key)] = { key, value };
    }
    int Find(uint64_t key) const // -1 = not in it
    {
        return at_[PlaceOf(key)].value;
    }

private:
    struct Entry {
        uint64_t key = 0;
        int value = -1; // -1 = free
    };
    size_t PlaceOf(uint64_t key) const // where it is or would be
    {
        size_t i = (size_t)((key ^ key >> 29) * 0x9E3779B97F4A7C15ull >> 32);
        while (at_[i &= at_.size() - 1].value >= 0 && at_[i].key != key) ++i;
        return i;
    }
    std::vector<Entry> at_ = std::vector<Entry>(1); // a power of two, at most half full
};
