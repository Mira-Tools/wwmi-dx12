// Run from the repository root. The optional directory holds local *.ps.cso dumps.
// The transformer sees only shader bytes, never a file name or a list of expected hashes.
#include "../../reshade_addon/rabbitfx/regex_dxil.h"
#include "../../reshade_addon/rabbitfx/dxil_text.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>

namespace fs = std::filesystem;

static RegexInsert StarInsert()
{
    RegexInsert ins;
    ins.at = RegexInsertAt::StarCoverage;
    ins.decls = { "dcl_resource_texture2d (float,float,float,float) t116",
        "dcl_resource_texture2d (float,float,float,float) t117" };
    return ins;
}

static void DumpTest(const fs::path& folder)
{
    unsigned hits = 0, gates = 0, total = 0, failures = 0;
    std::map<std::string, unsigned> reasons;
    std::ofstream report("build_addon/star-results.csv");
    report << "file,gates,bytes,t116,t117\n";
    for (const auto& file : fs::directory_iterator(folder)) {
        if (!file.path().filename().wstring().ends_with(L".ps.cso")) continue;
        ++total;
        const std::string name = file.path().filename().string();
        std::ifstream stream(file.path(), std::ios::binary);
        std::vector<char> b((std::istreambuf_iterator<char>(stream)), {});
        RegexDxilResult result;
        report << name << ',';
        if (!RegexDxilApply(b.data(), b.size(), StarInsert(), {}, result)) {
            ++reasons[result.why];
            if (!result.why.starts_with("translate: ")) {
                ++failures;
                fprintf(stderr, "%s: %s\n", name.c_str(), result.why.c_str());
            }
            assert(result.srvs.empty() && result.code.empty());
            report << "0,0,,\n";
            continue;
        }
        assert(result.star_sites && result.srvs.size() == 2 && result.srvs[0].declared == 116 &&
            result.srvs[1].declared == 117 && result.srvs[0].placed != result.srvs[1].placed);
        ++hits;
        gates += result.star_sites;
        report << result.star_sites << ',' << result.code.size() << ',' << result.srvs[0].placed << ','
               << result.srvs[1].placed << '\n';
        if (hits == 1) {
            RegexDxilResult twice;
            assert(!RegexDxilApply(result.code.data(), result.code.size(), StarInsert(), {}, twice));
        }
    }
    printf("DXIL dump: %u shaders, %u patched, %u gates, %u rejected, %u validation errors\n",
        total, hits, gates, total - hits, failures);
    for (auto& [reason, n] : reasons) printf("%u %s\n", n, reason.substr(0, 160).c_str());
    assert(total && !failures);
}

static std::vector<uint8_t> Compile(const std::string& text, const wchar_t* model)
{
    using namespace DxilText;
    DxcCreateInstanceProc dxc = nullptr, dxil = nullptr;
    std::string why;
    assert(Factories(dxc, dxil, why));
    Com<IDxcLibrary> lib;
    Com<IDxcCompiler> compiler;
    Com<IDxcBlobEncoding> src;
    Com<IDxcOperationResult> result;
    Com<IDxcBlob> code;
    assert(SUCCEEDED(dxc(CLSID_DxcLibrary, __uuidof(IDxcLibrary), (void**)&lib)));
    assert(SUCCEEDED(dxc(CLSID_DxcCompiler, __uuidof(IDxcCompiler), (void**)&compiler)));
    assert(SUCCEEDED(lib->CreateBlobWithEncodingOnHeapCopy(text.data(), (UINT)text.size(), CP_UTF8, &src)));
    // DXC 2021 uses branching short-circuit expressions. The dumped materials use a select.
    const wchar_t* args[] = { L"-validator-version", L"1.8", L"-HV", L"2018" };
    assert(SUCCEEDED(compiler->Compile(src.p, L"star.hlsl", L"main", model, args, 4, nullptr, 0, nullptr, &result)));
    HRESULT status;
    assert(SUCCEEDED(result->GetStatus(&status)));
    if (FAILED(status)) fprintf(stderr, "%s\n", ErrText(result.p).c_str());
    assert(SUCCEEDED(status) && SUCCEEDED(result->GetResult(&code)));
    const auto* bytes = (const uint8_t*)code->GetBufferPointer();
    return { bytes, bytes + code->GetBufferSize() };
}

void RenderStars(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& original, const std::vector<uint8_t>& ps);

static void MaterialTest()
{
    const auto vs = Compile(R"(
        float4 main(uint id:SV_VertexID, out float2 uv:TEXCOORD0):SV_Position {
            uv = float2((id << 1) & 2, id & 2);
            return float4(uv * float2(2,-2) + float2(-1,1), 0, 1);
        })", L"vs_6_0");
    const std::string material = R"(
        Texture2D<float4> stars : register(t0);
        Texture2D<float4> mask : register(t1);
        SamplerState colorSampler : register(s1);
        cbuffer Params : register(b0) { float speed; float power; float bias; }
        float4 main(float4 screen:SV_Position, float2 uv:TEXCOORD0):SV_Target {
            float2 pos = uv + float2(speed * 600.0, 0);
            float3 rgb = stars.SampleBias(colorSampler, pos, bias).xyz;
            float x = mask.SampleBias(colorSampler, uv, bias).x;
            float k = x <= 0 ? 0 : exp2(log2(x) * power);
            return float4(rgb * k, 1);
        })";
    const auto original = Compile(material, L"ps_6_0");
    RegexDxilResult patch;
    if (!RegexDxilApply(original.data(), original.size(), StarInsert(), {}, patch)) {
        fprintf(stderr, "Synthetic material rejected: %s\n", patch.why.c_str());
        std::ofstream("build_addon/star-original.cso", std::ios::binary).write((const char*)original.data(), original.size());
        std::abort();
    }
    assert(patch.star_sites == 1 && patch.srvs.size() == 2 && patch.srvs[0].placed == 2 && patch.srvs[1].placed == 3);
    // Similar shaders lacking the animated branch, blue-mask sampler or CB power must stay untouched.
    for (auto [from, to] : { std::pair{"600.0", "599.0"}, {"s1", "s0"}, {"* power", "* 1.7"},
             {"x <= 0", "x <= 0.5"}, {"stars.SampleBias(colorSampler, pos, bias)",
                 "stars.SampleBias(colorSampler, float2(0,uv.y), speed * 600.0)"},
             {"mask.SampleBias(colorSampler, uv, bias)", "mask.SampleBias(colorSampler, float2(0,uv.y), bias)"},
             {"rgb * k", "float3(rgb.xy * k, rgb.z)"} }) {
        std::string other = material;
        other.replace(other.find(from), strlen(from), to);
        const auto candidate = Compile(other, L"ps_6_0");
        RegexDxilResult refused;
        assert(!RegexDxilApply(candidate.data(), candidate.size(), StarInsert(), {}, refused));
        assert(refused.srvs.empty() && refused.code.empty());
    }
    RenderStars(vs, original, patch.code);
}

int wmain(int argc, wchar_t** argv)
{
    std::string why;
    assert(DxilText::Init(L"third_party\\dxc\\bin\\x64", why));
    if (argc > 1) DumpTest(argv[1]);
    MaterialTest();
}
