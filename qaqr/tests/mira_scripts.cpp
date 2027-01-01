// What a load leaves behind. The text of the scripts lies in blocks that go as a whole when the add-on has read it, so a
// piece that somebody kept is not merely out of date: the memory is no longer there. And a buffer that a Mod gives up
// has to go too, whoever bound it last.
#include "mira_table.h"
#include "../../reshade_addon/mods/component_table.h"
#include <map>

namespace MigotoPort {
void FlushPendingUploads(ID3D12GraphicsCommandList* cl);
}

namespace {
using Lines = std::vector<std::wstring>;

struct Expected {
    std::map<std::wstring, Lines> sections;
    int seen = 0; // loads that were read while the text was there
    bool right = true;
};

std::wstring Wide(std::string_view utf8)
{
    std::wstring out(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), out.data(), (int)out.size());
    return out;
}

// Scripts of another length with every load, so that nothing lies where it lay before.
Expected Write(const std::filesystem::path& root, int load)
{
    Expected out;
    for (int file = 0; file < 3; ++file) {
        const std::string space = "text" + std::to_string(file);
        std::string text = "namespace = " + space + "\n[Constants]\nglobal $sum = 0\n";
        for (int s = 0; s < 40 + 90 * (load % 3); ++s) {
            // The middle file is the one with names past ASCII, which the parser keeps another way.
            const std::string name = (file == 1 ? "\xE9\x83\xA8\xE4\xBB\xB6" : "Part") + std::to_string(s);
            char number[32];
            snprintf(number, sizeof number, "%08x", 0x10000000 + file * 0x1000 + s);
            std::vector<std::string> lines{ std::string("hash = ") + number, "match_priority = " + std::to_string(s) };
            for (int k = 0; k <= (s + load) % 7; ++k) {
                lines.push_back("if $sum < " + std::to_string(load * 100 + k));
                lines.push_back("$sum = $sum + " + std::to_string(load * 1000 + s));
                lines.push_back("endif");
            }
            text += "\n[TextureOverride" + name + "]\n; of load " + std::to_string(load) + "\n";
            Lines& want = out.sections[L"TextureOverride\\" + Wide(space) + L"\\" + Wide(name)];
            for (const std::string& line : lines) {
                text += std::string(s % 3, ' ') + line + (s % 2 ? "  \r\n" : "\n");
                want.push_back(Wide(line));
            }
        }
        std::ofstream(root / "Mods" / (space + ".ini"), std::ios::binary) << text;
    }
    return out;
}

Lines LinesOf(const std::wstring& section)
{
    Lines out;
    PortApi::ForEachSectionLine(
        section.c_str(), [](const wchar_t* line, void* user) { static_cast<Lines*>(user)->push_back(line); }, &out);
    return out;
}

Lines KeysOf(const std::wstring& section)
{
    Lines out;
    PortApi::ForEachSectionKey(
        section.c_str(),
        [](const wchar_t* key, const wchar_t* value, void* user) {
            static_cast<Lines*>(user)->push_back(*value ? std::wstring(key) + L" = " + value : key);
        },
        &out);
    return out;
}

void Read(void* user)
{
    Expected& e = *static_cast<Expected*>(user);
    BuildModSet(nullptr); // reads what it needs of every Mod
    for (const auto& [section, want] : e.sections) {
        const Lines keys = KeysOf(section);
        wchar_t folder[MAX_PATH]{};
        bool right = LinesOf(section) == want && keys.size() == want.size() &&
            PortApi::SectionFolder(section.c_str(), folder, std::size(folder));
        for (size_t i = 0; right && i < keys.size(); ++i) // a condition has its `=` elsewhere, and endif none
            right = want[i].starts_with(L"if ") || want[i] == L"endif" || keys[i] == want[i];
        e.right &= right;
    }
    ++e.seen;
}

void Reload(Gpu& gpu)
{
    const unsigned before = PortApi::LoadGeneration();
    PortApi::RequestReload();
    for (int i = 0; i < 20 && PortApi::LoadGeneration() == before; ++i) Frame(gpu);
    REQUIRE(PortApi::LoadGeneration() != before);
}

// Counts an object that goes, whoever held it last.
struct Gone final : IUnknown {
    ULONG users = 1;
    int* count;
    explicit Gone(int* c)
        : count(c)
    {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override
    {
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++users; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --users;
        if (!left) {
            ++*count;
            delete this;
        }
        return left;
    }
};

void Watch(ID3D12Resource* res, int* count)
{
    static constexpr GUID kGuid = { 0x52d6c1a0, 0x7b0e, 0x4b39, { 0x9a, 0x11, 0x3c, 0x60, 0x0d, 0x8e, 0x52, 0x17 } };
    Gone* const watch = new Gone(count);
    REQUIRE(SUCCEEDED(res->SetPrivateDataInterface(kGuid, watch)));
    watch->Release();
}

void Evicted(Gpu& gpu)
{
    const std::wstring name = L"resource\\mod\\mesh"; // as their table has it
    const std::wstring part = Section(L"mod", L"part");
    const PortApi::ModDraw draw{ true, 300, 0, 0, 1, 0, true };
    const auto bind = [&] {
        auto info = draw.Info();
        REQUIRE(PortApi::RunSectionByName(part.c_str(), &info));
        PortApi::RunPendingPost();
        PortApi::BufferResourceInfo of;
        REQUIRE(PortApi::GetBufferResource(name.c_str(), &of) && of.dx12);
        return of.dx12;
    };
    int gone = 0;
    for (int i = 1; i <= 3; ++i) { // bound, given up, and bound again from its file
        Watch(bind(), &gone);
        gpu.Begin(); // what is in the file goes to the buffer with the first draw, and holds it until then
        MigotoPort::FlushPendingUploads(gpu.list.Get());
        gpu.Submit();
        Frame(gpu);
        CHECK(gone == i - 1);
        CHECK(PortApi::EvictBuffers({ name }) == 1);
        for (int f = 0; f < 6; ++f) Frame(gpu);
        CHECK(gone == i);
    }
}
} // namespace

void TestScripts()
{
    Gpu gpu;
    const auto root = Scripts(gpu, "scripts",
        { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\nconfig_initialization_delay = 0\n"
                        "[Include]\ninclude = Mods\\mod.ini\ninclude_recursive = Mods\n" },
            { "Mods/mod.ini", R"(namespace = mod
[TextureOverridePart]
hash = 11112222
vs-t7 = ResourceMesh
vs-t7 = null
[ResourceMesh]
type = Buffer
format = R32G32B32A32_FLOAT
filename = mesh.buf
)" },
            { "Mods/mesh.buf", std::string(4096, 1) } });
    FakeApi fake(gpu.device.Get());
    g_mod_textures.Init(fake.Device());
    g_mod_textures.LoadTextureOverrides();
    for (int i = 0; i < 3; ++i) Frame(gpu);

    size_t lines = 0;
    for (int load = 1; load <= 6; ++load) {
        Expected e = Write(root, load);
        PortApi::SetParseObserver(&Read, &e);
        Reload(gpu);
        CHECK(e.seen == 1 && e.right);
        for (const auto& [section, want] : e.sections) lines += want.size();
        // Now the text is gone. Who asks for it is told so, and what is kept of it is a copy.
        const std::wstring last = e.sections.rbegin()->first;
        wchar_t out[MAX_PATH]{};
        CHECK(LinesOf(last).empty() && KeysOf(last).empty() && PortApi::HasSection(last.c_str()));
        CHECK(PortApi::NamespaceForIni((root / "Mods/text2.ini").c_str(), out, std::size(out)) && !wcscmp(out, L"text2"));
        static std::vector<std::wstring> ran; // the lines of the commands, as the log has them
        ran.clear();
        PortApi::SetCommandObserver([](const wchar_t* line, void*) { ran.push_back(line); }, nullptr);
        for (const auto& [section, want] : e.sections) PortApi::RunSectionByName(section.c_str(), nullptr);
        PortApi::SetCommandObserver(nullptr, nullptr);
        const auto known = [&](const std::wstring& line) {
            const size_t at = line.find(L"] ");
            const auto s = at == line.npos ? e.sections.end() : e.sections.find(line.substr(1, at - 1));
            return s != e.sections.end() && std::ranges::find(s->second, line.substr(at + 2)) != s->second.end();
        };
        CHECK(ran.size() > e.sections.size() && std::ranges::all_of(ran, known));
        if (!ran.empty() && !std::ranges::all_of(ran, known)) printf("  such as \"%ls\"\n", ran[0].c_str());
    }
    printf("  %zu lines of 6 loads read and let go\n", lines);
    PortApi::SetParseObserver(&BuildModSet, nullptr);
    Evicted(gpu);
    MiraDx12::Shutdown();
}
