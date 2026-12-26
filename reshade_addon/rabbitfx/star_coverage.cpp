// DeniaStarCoverage: identify the material's scalar power curve by def-use edges.
// The other side of all three RGB multiplications must sample animated texture coordinates.
#include "star_coverage.h"
#include <algorithm>
#include <cctype>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace {
using namespace DxilText;
using View = std::string_view;
using Values = std::vector<View>;
using Set = std::unordered_set<View>;

struct Instruction {
    View rhs;
    Values inputs;
    Values users;
};

bool NameChar(char c)
{
    return std::isalnum((unsigned char)c) || c == '_' || c == '.' || c == '-';
}

// The views point into the disassembly. Finish matching and collect all edit offsets before modifying it.
class Graph {
    std::unordered_map<View, Instruction> ops_;
public:
    explicit Graph(View body)
    {
        while (!body.empty()) {
            const auto eol = body.find('\n');
            auto line = body.substr(0, eol);
            body.remove_prefix(eol == View::npos ? body.size() : eol + 1);
            const auto start = line.find_first_not_of(" \t");
            if (start == View::npos || line[start] != '%') continue;
            line.remove_prefix(start);
            const auto eq = line.find(" = ");
            if (eq == View::npos) continue;
            auto rhs = line.substr(eq + 3);
            rhs = rhs.substr(0, rhs.find(';'));
            rhs = rhs.substr(0, rhs.find_last_not_of(" \t\r") + 1);
            ops_[line.substr(0, eq)].rhs = rhs;
        }
        for (auto& [name, op] : ops_) {
            for (size_t pos = 0; (pos = op.rhs.find('%', pos)) != View::npos;) {
                size_t end = pos + 1;
                while (end < op.rhs.size() && NameChar(op.rhs[end])) ++end;
                auto it = ops_.find(op.rhs.substr(pos, end - pos));
                if (it != ops_.end()) {
                    op.inputs.push_back(it->first);
                    it->second.users.push_back(name);
                }
                pos = end;
            }
        }
    }

    const Instruction& operator[](View name) const
    {
        static const Instruction empty;
        auto it = ops_.find(name);
        return it == ops_.end() ? empty : it->second;
    }
    Set Ancestors(View start) const
    {
        Set seen;
        Values stack{ start };
        while (!stack.empty()) {
            const auto at = stack.back();
            stack.pop_back();
            if (!seen.insert(at).second) continue;
            const auto& v = (*this)[at].inputs;
            stack.insert(stack.end(), v.begin(), v.end());
        }
        return seen;
    }
    View Factor(View mul, View input) const
    {
        const auto& op = (*this)[mul];
        if (!op.rhs.starts_with("fmul ") || op.inputs.size() != 2) return {};
        if (op.inputs[0] == input) return op.inputs[1];
        if (op.inputs[1] == input) return op.inputs[0];
        return {};
    }
    bool ConstantLane(View value) const
    {
        const auto& op = (*this)[value];
        return op.rhs.starts_with("extractvalue %dx.types.CBufRet.f32 ") && op.inputs.size() == 1 &&
            (*this)[op.inputs[0]].rhs.starts_with("call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(");
    }
    static bool Sample(View rhs)
    {
        return rhs.starts_with("call %dx.types.ResRet.f32 @dx.op.sampleBias.f32(") ||
            rhs.starts_with("call %dx.types.ResRet.f32 @dx.op.sample.f32(");
    }
    // Inspect the actual coordinate operands. Counting SSA inputs alone would mistake
    // a sample bias for a coordinate when either coordinate is a literal.
    static std::pair<View, View> Coordinates(View sample)
    {
        auto coordinate = [&]() -> View {
            const auto next = sample.find(", float ");
            if (next == View::npos) return {};
            sample.remove_prefix(next + 8);
            return sample.substr(0, sample.find(','));
        };
        const View x = coordinate();
        const View y = coordinate();
        if (coordinate() != "undef") return {}; // not Texture2D
        return { x, y };
    }
    bool UsesUV0(View sample, const std::string& uvLoad) const
    {
        const auto [x, y] = Coordinates(sample);
        unsigned lanes = 0;
        for (View axis : { x, y })
            for (View v : Ancestors(axis)) {
                const auto rhs = (*this)[v].rhs;
                if (!rhs.starts_with(uvLoad)) continue;
                if (rhs.substr(uvLoad.size()).starts_with("0,")) lanes |= 1;
                if (rhs.substr(uvLoad.size()).starts_with("1,")) lanes |= 2;
            }
        return lanes == 3;
    }
    bool AnimatedRGB(View gate) const
    {
        const auto& uses = (*this)[gate].users;
        if (uses.size() != 3) return false;
        Set samples;
        for (size_t i = 0; i < 3; ++i) {
            const View channel = Factor(uses[i], gate);
            if (channel.empty()) return false;
            const Set upstream = Ancestors(channel);
            if (i == 0) {
                for (auto v : upstream)
                    if (Sample((*this)[v].rhs)) samples.insert(v);
            } else {
                std::erase_if(samples, [&](View v) { return !upstream.contains(v); });
            }
            if (samples.empty()) return false;
        }
        for (auto sample : samples) {
            const auto [x, y] = Coordinates((*this)[sample].rhs);
            for (View axis : { x, y }) {
                for (auto v : Ancestors(axis)) {
                    const auto rhs = (*this)[v].rhs;
                    if (rhs.starts_with("fmul ") &&
                        (rhs.ends_with(", 6.000000e+02") || rhs.find("float 6.000000e+02, ") != View::npos)) return true;
                }
            }
        }
        return false;
    }

    struct Site { View value, compare, logarithm; };
    std::vector<Site> Sites(long long uv) const
    {
        const auto uvLoad = "call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(uv) + ", i32 0, i8 ";
        std::vector<Site> sites;
        for (const auto& [name, src] : ops_) {
            if (!Sample(src.rhs) || src.users.size() != 1) continue;
            const View value = src.users.front();
            const auto& lane = (*this)[value];
            if (!lane.rhs.starts_with("extractvalue %dx.types.ResRet.f32 ") || lane.users.size() != 2) continue;
            View cmp, log;
            for (const auto v : lane.users) {
                auto rhs = (*this)[v].rhs;
                if (rhs.starts_with("call float @dx.op.unary.f32(i32 23, float ")) log = v;
                if ((rhs.starts_with("fcmp fast ole float ") || rhs.starts_with("fcmp ole float ")) &&
                    (rhs.ends_with(", 0.000000e+00") || rhs.ends_with(", 0x3E60000040000000"))) cmp = v;
            }
            if (cmp.empty() || log.empty() || (*this)[cmp].users.size() != 1 || (*this)[log].users.size() != 1 ||
                !UsesUV0(src.rhs, uvLoad)) continue;
            // Only this precise select(nearZero(x), 0, exp2(log2(x) * cb[...] )) is a gate.
            const auto mul = (*this)[log].users.front();
            if ((*this)[mul].users.size() != 1 || !ConstantLane(Factor(mul, log))) continue;
            const auto exp = (*this)[mul].users.front();
            if ((*this)[exp].users.size() != 1 ||
                !(*this)[exp].rhs.starts_with("call float @dx.op.unary.f32(i32 21, float ")) continue;
            const auto select = (*this)[exp].users.front();
            const std::string want = "select i1 " + std::string(cmp) + ", float 0.000000e+00, float " +
                std::string(exp);
            if ((*this)[select].rhs == want && AnimatedRGB(select))
                sites.push_back({ value, (*this)[cmp].rhs, (*this)[log].rhs });
        }
        std::sort(sites.begin(), sites.end(), [](const Site& a, const Site& b) {
            return a.value.data() < b.value.data();
        });
        return sites;
    }
};

// Use signature IDs and sampler range IDs from metadata, not the register numbers as IDs.
bool Bindings(const Module& m, int inputs, int samplers, long long& uv, long long& sampler)
{
    for (const auto& ref : Operands(m.Node(inputs))) {
        const auto f = Operands(m.Node(NodeRef(ref)));
        if (f.size() < 11 || f[1] != "!\"TEXCOORD\"" || f[2] != "i8 9" || f[5] != "i8 2" || f[7] != "i8 2")
            continue;
        const auto indices = Operands(m.Node(NodeRef(f[4])));
        if (!indices.empty() && indices[0] == "i32 0") IntOf(f[0], uv);
    }
    for (const auto& ref : Operands(m.Node(samplers))) {
        const auto f = Operands(m.Node(NodeRef(ref)));
        long long first, count;
        if (f.size() < 7 || f[3] != "i32 0" || f[6] != "i32 0" ||
            !IntOf(f[4], first) || !IntOf(f[5], count)) continue;
        if (first <= 1 && count > 1 - first) IntOf(f[0], sampler);
    }
    return uv >= 0 && sampler >= 0;
}

// Both maps are required by the draw hook. Sample once at entry so derivatives remain
// valid and multiple material branches use exactly the same UV0 and coverage.
std::string Coverage(long long uv, long long sampler, const std::string& normal, const std::string& blue)
{
    std::string ir;
    auto emit = [&](std::string name, std::string rhs) { ir += "  %star_" + name + " = " + rhs + "\n"; };
    emit("s", "call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 " + std::to_string(sampler) +
        ", i32 1, i1 false)");
    for (int i = 0; i < 2; ++i)
        emit(i ? "v" : "u", "call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(uv) +
            ", i32 0, i8 " + std::to_string(i) + ", i32 undef)");
    for (int i = 0; i < 2; ++i) {
        const std::string tag = i ? "blue" : "base";
        emit(tag, "call %dx.types.ResRet.f32 @dx.op.sample.f32(i32 60, %dx.types.Handle " + (i ? blue : normal) +
            ", %dx.types.Handle %star_s, float %star_u, float %star_v, float undef, float undef, "
            "i32 0, i32 0, i32 undef, float undef)");
        for (int c = 0; c < 3; ++c)
            emit(tag + std::to_string(c), "extractvalue %dx.types.ResRet.f32 %star_" + tag + ", " + std::to_string(c));
    }
    for (int c = 0; c < 3; ++c) {
        const auto n = std::to_string(c);
        emit("d" + n, "fsub float %star_blue" + n + ", %star_base" + n);
        emit("abs" + n, "call float @dx.op.unary.f32(i32 6, float %star_d" + n + ")");
    }
    emit("rg", "call float @dx.op.binary.f32(i32 35, float %star_abs0, float %star_abs1)");
    emit("peak", "call float @dx.op.binary.f32(i32 35, float %star_rg, float %star_abs2)");
    emit("shift", "fsub float %star_d2, %star_d0");
    emit("mask", "call float @dx.op.binary.f32(i32 36, float %star_peak, float %star_shift)");
    emit("ramp", "call float @dx.op.tertiary.f32(i32 46, float %star_mask, float 1.250000e+01, float -5.000000e-01)");
    emit("weight", "call float @dx.op.unary.f32(i32 7, float %star_ramp)");
    return ir;
}
} // namespace

unsigned ApplyStarCoverage(DxilText::Module& m, size_t begin, size_t end, int inputs, int samplers,
    const std::string& normal, const std::string& blue, std::string& why)
{
    const View body(m.t.data() + begin, end - begin);
    long long uv = -1, sampler = -1;
    if (body.find("%star_") != View::npos || !Bindings(m, inputs, samplers, uv, sampler)) {
        why = "already patched or missing linear UV0 / sampler s1";
        return 0;
    }
    if (body.find("6.000000e+02") == View::npos) {
        why = "no animated scale";
        return 0;
    }
    const Graph graph(body);
    const auto sites = graph.Sites(uv);
    if (sites.empty()) {
        why = "no animated texture and scalar power gate feeding the same RGB";
        return 0;
    }
    struct Edit { size_t pos, len; std::string text; };
    std::vector<Edit> edits;
    for (const auto& site : sites) {
        const auto name = "%star_value" + std::to_string(edits.size() / 3);
        auto offset = [&](View v) { return static_cast<size_t>(v.data() - m.t.data()); };
        const auto next = m.t.find('\n', offset(site.value));
        edits.push_back({ next + 1, 0, "  " + name + " = fmul float " + std::string(site.value) + ", %star_weight\n" });
        for (View rhs : {site.compare, site.logarithm})
            edits.push_back({ offset(rhs) + rhs.find(site.value), site.value.size(), name });
    }
    std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.pos > b.pos; });
    for (const auto& e : edits) m.t.replace(e.pos, e.len, e.text);
    m.t.insert(begin, Coverage(uv, sampler, normal, blue));
    return (unsigned)sites.size();
}
