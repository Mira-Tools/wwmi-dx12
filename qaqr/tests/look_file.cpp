// tex_look.bin read through a mapping: every reference is there, the file is replaced while it is mapped, and what was
// read from the old one is still whole in the new one. A file cut short keeps what came before the cut.
#include "../../reshade_addon/textures/tex_look.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

namespace {
namespace fs = std::filesystem;
constexpr uint32_t kPatchCount = (uint32_t)texlook::kPatches;
constexpr size_t kHead = 20;
constexpr size_t kRecordHead = 4 + 1 + 1 + sizeof(texlook::LookSig::w) + sizeof(texlook::LookSig::h) +
    sizeof(texlook::LookSig::pw) + sizeof(texlook::LookSig::ph);

template <typename T> void Put(std::string& s, T v)
{
    s.append(reinterpret_cast<const char*>(&v), sizeof v);
}

std::string Record(uint32_t target)
{
    texlook::LookSig g;
    std::string s;
    Put(s, target);
    Put(s, (uint8_t)1); // codec
    Put(s, (uint8_t)4); // channels
    Put(s, (decltype(g.w))1024);
    Put(s, (decltype(g.h))1024);
    Put(s, (decltype(g.pw))16);
    Put(s, (decltype(g.ph))16);
    for (uint32_t i = 0; i < kPatchCount * 16 * 16 * 4; ++i) s += (char)((i * 7 + target * 13) ^ (i >> 5));
    return s;
}

std::string Header(uint32_t magic, uint32_t refs)
{
    std::string s;
    Put(s, magic);
    Put(s, 1u); // algorithm
    Put(s, 5u); // generation
    Put(s, refs);
    Put(s, 0u); // verdicts
    return s;
}

std::string Read(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    return { std::istreambuf_iterator<char>(f), {} };
}

std::map<uint32_t, std::string> Records(const std::string& file)
{
    uint32_t n = 0;
    memcpy(&n, file.data() + 12, 4);
    const size_t size = Record(1).size();
    std::map<uint32_t, std::string> out;
    for (uint32_t i = 0; i < n; ++i) {
        const std::string r = file.substr(kHead + i * size, size);
        uint32_t target = 0;
        memcpy(&target, r.data(), 4);
        out[target] = r;
    }
    return out;
}
}

void TestLookFile()
{
    const fs::path dir = fs::absolute("build_addon/compat-look");
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path file = dir / kTexLookFile;
    assert(Record(1).size() == kRecordHead + kPatchCount * 16 * 16 * 4);
    std::string whole = Header(0x4b4c5854, 200);
    for (uint32_t t = 1; t <= 200; ++t) whole += Record(t);
    std::ofstream(file, std::ios::binary) << whole;

    auto first = std::make_unique<TexLook>();
    first->Init(dir.wstring());
    first->Retract({ 7 });
    first->OnExit(); // written over the file `first` has mapped
    auto now = Records(Read(file));
    assert(now.size() == 199 && !now.count(7));
    for (const auto& [target, r] : now) assert(r == Record(target));
    first->Retract({ 8 }); // once more, from the mapping of a file that is no longer there
    first->OnExit();
    now = Records(Read(file));
    assert(now.size() == 198 && !now.count(8));
    for (const auto& [target, r] : now) assert(r == Record(target));
    first.reset();
    assert(!fs::exists(file.wstring() + L".old") && !fs::exists(file.wstring() + L".tmp"));

    std::ofstream(file, std::ios::binary) << whole.substr(0, kHead + Record(1).size() * 150 + 100);
    TexLook cut;
    cut.Init(dir.wstring());
    cut.Retract({ 1 });
    cut.OnExit();
    assert(Records(Read(file)).size() == 149);
    std::ofstream(file, std::ios::binary).close(); // empty: nothing to map
    TexLook empty;
    empty.Init(dir.wstring());
    puts("The look file through a mapping passed.");
}
