// Build with the same include paths and Release objects as compat.cpp.
// This sample needs neither the game nor a local copy of the mask mod.
#include "globals.h"
#include "ShaderRegex.h"
#include "port_api_internal.h"
#include "../../reshade_addon/rabbitfx/dxil_text.h"
#include "../../reshade_addon/rabbitfx/regex_dxil.h"
#include "../../reshade_addon/rabbitfx/regex_view.h"
#include "../../reshade_addon/rabbitfx/rfx_dxil.h"
#include <cassert>

void TestMaskQueue(const void* data, size_t size);

void TestRegexMask()
{
    using namespace DxilText;
    std::string why;
    assert(RfxDxilInit(L"third_party\\dxc\\bin\\x64", why));
    DxcCreateInstanceProc dxc = nullptr;
    assert(Factory(dxc, why));
    Com<IDxcLibrary> lib;
    Com<IDxcCompiler> compiler;
    Com<IDxcBlobEncoding> source;
    Com<IDxcOperationResult> result;
    Com<IDxcBlob> code;
    assert(SUCCEEDED(dxc(CLSID_DxcLibrary, __uuidof(IDxcLibrary), (void**)&lib)));
    assert(SUCCEEDED(dxc(CLSID_DxcCompiler, __uuidof(IDxcCompiler), (void**)&compiler)));
    const char hlsl[] =
        "Texture2D<float4> tex : register(t0); SamplerState samp : register(s1);"
        "float4 main(float2 uv:TEXCOORD0):SV_Target { return tex.Sample(samp, uv); }";
    assert(SUCCEEDED(lib->CreateBlobWithEncodingOnHeapCopy(hlsl, sizeof(hlsl) - 1, CP_UTF8, &source)));
    // Use the validator version supported by the bundled compiler.
    const wchar_t* args[] = { L"-validator-version", L"1.8" };
    assert(SUCCEEDED(compiler->Compile(source.p, L"test.hlsl", L"main", L"ps_6_0", args, 2, nullptr, 0, nullptr, &result)));
    HRESULT status;
    assert(SUCCEEDED(result->GetStatus(&status)) && SUCCEEDED(status) && SUCCEEDED(result->GetResult(&code)));

    const auto size = code->GetBufferSize();
    const auto data = code->GetBufferPointer();
    std::string dis;
    RegexView view;
    assert(RfxDxilDisassemble(data, size, dis, why) && RegexViewBuild(dis, view, why));

    auto& group = shader_regex_groups[L"shaderregex_test"];
    group.ini_section = L"shaderregex_test";
    group.shader_models.insert("ps_5_0");
    group.declarations = { "dcl_resource_texture2d (float,float,float,float) t119" };
    group.temp_regs = { "size", "uv", "color", "gate" };
    auto& p = group.patterns[L"pattern"];
    std::string pattern = R"((?<head>dcl_input_ps\hlinear\h(?<uvin>v\d+)\.xy\n(?:dcl.*\n)*))";
    assert(p.compile(&pattern));
    p.do_replace = true;
    p.replace =
        R"(${head}resinfo_indexable(texture2d)(float,float,float,float) ${size}.xy, l(0), t119.xyzw\n)"
        R"(add ${gate}.x, ${size}.x, ${size}.y\nif_nz ${gate}.x\n)"
        R"(frc ${uv}.xy, ${uvin}.xy\nmul ${uv}.xy, ${uv}.xy, ${size}.xy\n)"
        R"(ftoi ${uv}.xy, ${uv}.xy\nmov ${uv}.z, l(0)\n)"
        R"(ld_indexable(texture2d)(float,float,float,float) ${color}.xyzw, ${uv}.xyzz, t119.xyzw\n)"
        R"(dp3 ${gate}.y, ${color}.xyz, l(0.25, 0.5, 0.25, 0.0)\n)"
        R"(mad ${gate}.z, ${gate}.y, l(2.0), l(0.0)\nge ${gate}.w, ${gate}.z, l(1.0)\n)"
        R"(movc ${gate}.z, ${gate}.w, l(1.0), ${gate}.z\nlt ${gate}.y, ${gate}.z, l(0.5)\n)"
        R"(if_nz ${gate}.y\ndiscard_nz ${gate}.x\nendif\nendif\n)";

    // An unset option permits this isolated mask. Global A29 stays off and the
    // normal patch planner cannot accidentally apply it to a different component.
    PortApi::EnableShaderRegex(false, true);
    PortApi::ShaderRegexParsed();
    assert(PortApi::ShaderRegexMaskSlot() == 119 && !PortApi::ShaderRegexEnabled());
    unsigned serial = 0;
    PortApi::ShaderRegexWanted(&serial);
    PortApi::ShaderRegexInput in{ 23, 'p', &view.text, &view.body };
    std::vector<PortApi::ShaderRegexPatch> planned;
    assert(PortApi::ShaderRegexPlan(&in, 1, serial, planned) && planned.empty());
    assert(PortApi::ShaderRegexPlan(&in, 1, serial, planned, 119) && planned.size() == 1);
    TestMaskQueue(data, size);

    // As the engine does it for a Mod that is switched off and on again (Mira/PackSwitch.h): no new parse, so the
    // serial stays, and the shaders are only planned again.
    shader_regex_group_index.push_back(&group);
    const uint32_t index[] = { (uint32_t)shader_regex_group_index.size() - 1 };
    const unsigned switches = PortApi::ShaderRegexSwitches();
    group.off = true;
    PortApi::ShaderRegexSwitched(index);
    assert(PortApi::ShaderRegexSwitches() != switches && !PortApi::ShaderRegexMaskSlot());
    assert(PortApi::ShaderRegexGroupsOff().contains(L"shaderregex_test"));
    planned.clear();
    assert(!PortApi::ShaderRegexPlan(&in, 1, serial, planned, 119) || planned.empty());
    group.off = false;
    PortApi::ShaderRegexSwitched(index);
    assert(PortApi::ShaderRegexGroupsOff().empty() && PortApi::ShaderRegexMaskSlot() == 119);
    planned.clear();
    assert(PortApi::ShaderRegexPlan(&in, 1, serial, planned, 119) && planned.size() == 1);
    shader_regex_group_index.pop_back();

    PortApi::EnableShaderRegex(false);
    assert(!PortApi::ShaderRegexMaskSlot());
    PortApi::ShaderRegexParsed();
    assert(!PortApi::ShaderRegexPlan(&in, 1, serial, planned, 119));

    const auto before = RegexInsertProbe(view.text);
    auto after = before;
    bool matched = false, patched = false;
    group.apply_regex_patterns(&after, &matched, &patched);
    RegexInsert insert;
    assert(matched && patched && RegexInsertFromPatch(before, after, insert, why));
    assert(insert.at == RegexInsertAt::Entry);
    RegexDxilResult out;
    if (!RegexDxilApply(data, size, insert, {}, out)) {
        fprintf(stderr, "Regex mask DXIL failed: %s\n", out.why.c_str());
        std::abort();
    }
    assert(out.srvs.size() == 1 && out.srvs[0].declared == 119 && out.srvs[0].placed == 1);
    assert(out.ll_after.find("@dx.op.discard(i32 82, i1 %rgx") != std::string::npos);
    assert(out.ll_after.find(" = and i1 %rgx") != std::string::npos);

    for (const auto* extra : { "mov r0.x, v99.x", "mov o0.x, r0.x", "mov r0.x, t119.x" }) {
        auto bad = insert;
        bad.code.emplace_back(extra); // invalid input, conditional temp escaping its block, unsupported read
        assert(!RegexDxilApply(data, size, bad, {}, out) && out.code.empty() && out.srvs.empty());
    }
}
