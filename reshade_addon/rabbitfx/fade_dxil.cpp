// See fade_dxil.h. The branch on a constant below one half, and the lesser of two constants on its yes side, are what
// rfx_dxil.cpp Decensor knows the fixed opacity by; the other side is the one at hand here.
#include "fade_dxil.h"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "Mira/NearFade.h"

namespace {

using namespace DxilText;
using Mira::NearFade::Graph;
using Mira::NearFade::Node;
using std::string_view;

struct Def {
    string_view name; // %12
    string_view text; // what follows its " = "
    size_t at = 0; // of the line
    uint32_t block = 0; // the one it stands in
    std::vector<uint32_t> users; // definitions; kOutside for anything else
};
constexpr uint32_t kOutside = ~0u;

bool NameChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.';
}

// A line's operands: what stands between the brackets of a call, or after an instruction's type, apart by commas.
std::vector<string_view> Split(string_view s)
{
    std::vector<string_view> out;
    while (!s.empty()) {
        const size_t comma = s.find(", ");
        out.push_back(s.substr(0, comma));
        if (comma == s.npos) break;
        s.remove_prefix(comma + 2);
    }
    for (string_view& o : out) // "float %12", "i32 7": the last word
        if (const size_t space = o.rfind(' '); space != o.npos) o.remove_prefix(space + 1);
    return out;
}

bool Number(string_view s, double& v)
{
    if (s.starts_with("0x")) {
        unsigned long long bits = 0;
        const auto r = std::from_chars(s.data() + 2, s.data() + s.size(), bits, 16);
        if (r.ptr != s.data() + s.size()) return false;
        memcpy(&v, &bits, sizeof v);
        return true;
    }
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

// The body of the shader by what it defines.
class Body {
public:
    explicit Body(const std::string& text)
        : text_(text)
    {
        size_t at = text.find("\ndefine void @");
        if (at == text.npos) return;
        const size_t end = text.find("\n}", at);
        at = text.find('\n', at + 1);
        uint32_t block = 0;
        while (at != text.npos && at < end) {
            const size_t start = at + 1;
            at = text.find('\n', start);
            string_view line(text.data() + start, at - start);
            if (line.starts_with("; <label>:")) {
                block = (uint32_t)strtoul(line.data() + 10, nullptr, 10);
                label_[block] = start;
                continue;
            }
            if (!line.starts_with("  ")) continue;
            line.remove_prefix(2);
            if (const size_t note = line.find("  ; "); note != line.npos) line = line.substr(0, note);
            const size_t eq = line.starts_with("%") ? line.find(" = ") : line.npos;
            if (eq == line.npos) {
                others_.push_back({ {}, line, start, block, {} });
                continue;
            }
            index_[line.substr(0, eq)] = (uint32_t)defs.size();
            defs.push_back({ line.substr(0, eq), line.substr(eq + 3), start, block, {} });
        }
        for (uint32_t i = 0; i < defs.size(); ++i) Names(defs[i].text, i);
        for (const Def& o : others_) Names(o.text, kOutside);
    }
    const Def* Find(string_view name) const
    {
        const auto it = index_.find(name);
        return it == index_.end() ? nullptr : &defs[it->second];
    }
    // The places a branch on `cond` leads to, its yes first.
    bool Branch(string_view cond, uint32_t& yes, uint32_t& no, uint32_t& from) const
    {
        for (const Def& o : others_) {
            if (!o.text.starts_with("br i1 ") || !o.text.substr(6).starts_with(cond) || NameChar(o.text[6 + cond.size()]))
                continue;
            const size_t a = o.text.find("label %");
            const size_t b = o.text.find("label %", a + 1);
            if (a == o.text.npos || b == o.text.npos) return false;
            yes = (uint32_t)strtoul(o.text.data() + a + 7, nullptr, 10);
            no = (uint32_t)strtoul(o.text.data() + b + 7, nullptr, 10);
            from = o.block;
            return true;
        }
        return false;
    }
    // Where a block begins; the first one has no label.
    size_t At(uint32_t block) const
    {
        const auto it = label_.find(block);
        return it == label_.end() ? 0 : it->second;
    }

    std::vector<Def> defs;

private:
    void Names(string_view s, uint32_t user)
    {
        for (size_t p = 0; (p = s.find('%', p)) != s.npos;) {
            size_t e = p + 1;
            while (e < s.size() && NameChar(s[e])) ++e;
            if (const auto it = index_.find(s.substr(p, e - p)); it != index_.end()) defs[it->second].users.push_back(user);
            p = e;
        }
    }
    const std::string& text_;
    std::vector<Def> others_;
    std::unordered_map<string_view, uint32_t> index_;
    std::unordered_map<uint32_t, size_t> label_;
};

// A float of a constant buffer: the handle it is loaded from, or nothing.
string_view BufferOf(const Body& body, string_view name)
{
    const Def* const d = body.Find(name);
    if (!d || !d->text.starts_with("extractvalue %dx.types.CBufRet.f32 %")) return {};
    const Def* const load = body.Find(Split(d->text.substr(13))[0]);
    if (!load || load->text.find("@dx.op.cbufferLoadLegacy.f32(") == string_view::npos) return {};
    const size_t h = load->text.find("%dx.types.Handle %");
    return h == string_view::npos ? string_view() : Split(load->text.substr(h))[0];
}

// The graph of one value, made from the definitions it hangs on.
class Reader {
public:
    Graph graph;
    std::vector<uint32_t> defs; // by node, kOutside for a literal

    Reader(const Body& body, long long position)
        : body_(body)
    {
        sv_z_ = "call float @dx.op.loadInput.f32(i32 4, i32 " + std::to_string(position) + ", i32 0, i8 ";
    }
    int Value(string_view s, int depth = 0)
    {
        double v = 0;
        if (!s.starts_with("%")) {
            const bool known = Number(s, v);
            const int n = known ? graph.Literal((float)v) : graph.Add({});
            defs.resize(graph.nodes.size(), kOutside);
            return n;
        }
        const Def* const d = body_.Find(s);
        if (!d || depth > 400) {
            const int n = graph.Add({});
            defs.resize(graph.nodes.size(), kOutside);
            return n;
        }
        const uint32_t id = (uint32_t)(d - body_.defs.data());
        if (const auto it = nodes_.find(id); it != nodes_.end()) return it->second;
        Node node;
        string_view t = d->text;
        std::vector<string_view> ops;
        const auto op = [&](string_view head, Node::Op what, size_t count, size_t skip = 0) {
            if (!t.starts_with(head)) return false;
            ops = Split(t.substr(head.size(), t.ends_with(')') ? t.size() - head.size() - 1 : t.npos));
            if (ops.size() != count + skip) return false;
            ops.erase(ops.begin(), ops.begin() + skip);
            node.op = what;
            return true;
        };
        const auto fast = [&](string_view name, Node::Op what) {
            return op(std::string(name) + " fast float ", what, 2) || op(std::string(name) + " float ", what, 2);
        };
        static constexpr string_view kUnary = "call float @dx.op.unary.f32(i32 ";
        static constexpr string_view kBinary = "call float @dx.op.binary.f32(i32 ";
        static constexpr string_view kTertiary = "call float @dx.op.tertiary.f32(i32 ";
        const int code = t.starts_with(kUnary) ? atoi(t.data() + kUnary.size())
            : t.starts_with(kBinary)           ? 1000 + atoi(t.data() + kBinary.size())
            : t.starts_with(kTertiary)         ? 2000 + atoi(t.data() + kTertiary.size())
                                               : 0;
        bool negate_second = false, absolute = false;
        if (t.starts_with(sv_z_) && (t[sv_z_.size()] == '2' || t[sv_z_.size()] == '3')) {
            node.op = Node::WAY;
        } else if (t.starts_with("phi float ")) {
            node.op = Node::CHOOSE;
            for (size_t p = 0; (p = t.find("[ ", p)) != t.npos; ++p) ops.push_back(t.substr(p + 2, t.find(',', p) - p - 2));
        } else if (op("select i1 ", Node::CHOOSE, 2, 1)) {
        } else if (fast("fadd", Node::ADD) || fast("fmul", Node::MULTIPLY) || fast("fdiv", Node::DIVIDE)) {
        } else if (fast("fsub", Node::ADD)) {
            negate_second = true;
        } else if (code == 7 && op(kUnary, Node::MOVE, 1, 1)) {
            node.saturate = true;
        } else if (code == 6 && op(kUnary, Node::MOVE, 1, 1)) {
            absolute = true;
        } else if ((code == 21 && op(kUnary, Node::EXP, 1, 1)) || (code == 23 && op(kUnary, Node::LOG, 1, 1)) ||
            (code == 1035 && op(kBinary, Node::MAX, 2, 1)) || (code == 1036 && op(kBinary, Node::MIN, 2, 1)) ||
            (code == 2046 && op(kTertiary, Node::MAD, 3, 1))) {
        } else if ((code == 24 || code == 25) && op(kUnary, Node::UNKNOWN, 1, 1)) {
            if (Squares(ops[0]) >= 2) { // the length of a vector, or one over it
                node.op = Node::WAY;
                ops.clear();
            }
        } else {
            node.op = Node::UNKNOWN; // all that it reads
            for (size_t p = 0; (p = t.find('%', p)) != t.npos;) {
                size_t e = p + 1;
                while (e < t.size() && NameChar(t[e])) ++e;
                if (body_.Find(t.substr(p, e - p))) ops.push_back(t.substr(p, e - p));
                p = e;
            }
        }
        nodes_[id] = -1; // a loop comes back to itself
        for (const string_view o : ops) {
            const int from = Value(o, depth + 1);
            node.args.push_back({ from < 0 ? graph.Add({}) : from });
        }
        if (negate_second && node.args.size() == 2) node.args[1].negate = true;
        if (absolute) node.args[0].absolute = true;
        const int n = graph.Add(std::move(node));
        defs.resize(graph.nodes.size(), kOutside);
        defs[n] = id;
        return nodes_[id] = n;
    }
    // Who uses a value outside of what was read is not for it alone.
    void Users(uint32_t merge, int merge_node)
    {
        for (size_t n = 0; n < defs.size(); ++n) {
            if (defs[n] == kOutside) continue;
            for (const uint32_t user : body_.defs[defs[n]].users) {
                if (user == merge)
                    graph.nodes[n].users.push_back(merge_node);
                else if (user == kOutside || !nodes_.count(user))
                    graph.nodes[n].users.push_back(-1);
            }
        }
    }

private:
    // How many squares a sum is made of, 0 when it is made of anything else.
    int Squares(string_view s, int depth = 0) const
    {
        const Def* const d = body_.Find(s);
        if (!d || depth > 4) return 0;
        const string_view t = d->text;
        if (t.starts_with("fmul fast float ")) {
            const auto o = Split(t.substr(16));
            return o.size() == 2 && o[0] == o[1] ? 1 : 0;
        }
        if (t.starts_with("fadd fast float ")) {
            const auto o = Split(t.substr(16));
            const int a = o.size() == 2 ? Squares(o[0], depth + 1) : 0, b = a ? Squares(o[1], depth + 1) : 0;
            return b ? a + b : 0;
        }
        if (t.starts_with("call float @dx.op.tertiary.f32(i32 46, ")) {
            const auto o = Split(t.substr(39, t.size() - 40));
            const int b = o.size() == 3 && o[0] == o[1] ? Squares(o[2], depth + 1) : 0;
            return b ? b + 1 : 0;
        }
        if (t.starts_with("call float @dx.op.dot")) {
            const size_t open = t.find("(i32 ");
            auto o = Split(t.substr(open + 1, t.size() - open - 2));
            o.erase(o.begin());
            const size_t half = o.size() / 2;
            return o.size() >= 4 && o.size() % 2 == 0 && std::equal(o.begin(), o.begin() + half, o.begin() + half) ? (int)half : 0;
        }
        return 0;
    }

    const Body& body_;
    std::string sv_z_;
    std::unordered_map<uint32_t, int> nodes_;
};

long long Position(const Module& m, int in_list_node)
{
    for (const auto& ref : Operands(m.Node(in_list_node))) {
        const auto f = Operands(m.Node(NodeRef(ref)));
        long long id = 0;
        if (f.size() > 1 && f[1] == "!\"SV_Position\"" && IntOf(f[0], id)) return id;
    }
    return -1;
}

} // namespace

NearFadeDxil ClearNearFade(Module& m, int in_list_node, std::string& why)
{
    why = "no near fade";
    static constexpr string_view kAsk = "fcmp fast ult float ";
    if (m.t.find("fcmp fast ult float %") == m.t.npos || m.t.find("@dx.op.discard(") == m.t.npos) return NearFadeDxil::kNone;
    const Body body(m.t);
    NearFadeDxil result = NearFadeDxil::kNone;
    struct Edit {
        size_t at, size;
        std::string text;
    };
    std::vector<Edit> edits;
    const auto fixed = [&](string_view v) { // the lesser of two constants of one buffer
        const Def* const d = body.Find(v);
        static constexpr string_view kMin = "call float @dx.op.binary.f32(i32 36, ";
        if (!d || !d->text.starts_with(kMin)) return false;
        const auto o = Split(d->text.substr(kMin.size(), d->text.size() - kMin.size() - 1));
        return o.size() == 2 && !BufferOf(body, o[0]).empty() && BufferOf(body, o[0]) == BufferOf(body, o[1]);
    };
    // Or one of them here, and the lesser right after the two sides met.
    const auto fixed_after = [&](string_view v, const Def& met) {
        const string_view buffer = BufferOf(body, v);
        if (buffer.empty() || met.users.size() != 1 || met.users[0] == kOutside) return false;
        static constexpr string_view kMin = "call float @dx.op.binary.f32(i32 36, ";
        const string_view t = body.defs[met.users[0]].text;
        if (!t.starts_with(kMin)) return false;
        const auto o = Split(t.substr(kMin.size(), t.size() - kMin.size() - 1));
        return o.size() == 2 && BufferOf(body, o[0] == met.name ? o[1] : o[0]) == buffer;
    };
    const auto look = [&](const Def& met, string_view camera) {
        Reader reader(body, Position(m, in_list_node));
        const int opacity = reader.Value(camera);
        const int merge = opacity + 1; // no node of the graph
        reader.Users((uint32_t)(&met - body.defs.data()), merge);
        const Graph::Finding f = reader.graph.Find(opacity, merge);
        if (f.share < 0 || reader.defs[f.share] == kOutside) {
            if (result == NearFadeDxil::kNone) {
                result = NearFadeDxil::kLeft;
                why = std::string("near fade left as it is: ") + f.why;
            }
            return;
        }
        const Def& d = body.defs[reader.defs[f.share]];
        edits.push_back({ d.at, 2 + d.name.size() + 3 + d.text.size(),
            "  " + std::string(d.name) + " = fadd fast float " + (f.visible ? "1.000000e+00" : "0.000000e+00") + ", 0.000000e+00" });
        result = NearFadeDxil::kCleared;
        why = "near fade: " + std::string(d.name) + " -> " + (f.visible ? "1" : "0");
    };

    for (const Def& c : body.defs) {
        if (!c.text.starts_with(kAsk)) continue;
        const auto asked = Split(c.text.substr(kAsk.size()));
        double half = 0;
        if (asked.size() != 2 || BufferOf(body, asked[0]).empty() || !Number(asked[1], half) || half != 0.5) continue;
        for (const uint32_t user : c.users) { // both sides worked out, and one chosen
            if (user == kOutside || !body.defs[user].text.starts_with("select i1 ")) continue;
            const auto o = Split(body.defs[user].text.substr(10));
            if (o.size() == 3 && o[0] == c.name && (fixed(o[1]) || fixed_after(o[1], body.defs[user]))) look(body.defs[user], o[2]);
        }
        uint32_t yes = 0, no = 0, from = 0;
        if (!body.Branch(c.name, yes, no, from)) continue;
        for (const Def& met : body.defs) {
            if (!met.text.starts_with("phi float ") || met.at < body.At(yes) || met.at < body.At(no)) continue;
            string_view values[2];
            uint32_t blocks[2]{};
            size_t n = 0;
            for (size_t p = 0; (p = met.text.find("[ ", p)) != string_view::npos; ++p, ++n) {
                const auto pair = Split(met.text.substr(p + 2, met.text.find(" ]", p) - p - 2));
                if (n < 2 && pair.size() == 2 && pair[1].starts_with("%")) {
                    values[n] = pair[0];
                    blocks[n] = (uint32_t)strtoul(pair[1].data() + 1, nullptr, 10);
                }
            }
            if (n != 2) continue;
            // The fixed side comes straight from the yes of the branch, or from the branch itself when it is empty.
            for (int i = 0; i < 2; ++i) {
                const uint32_t straight = met.block == yes ? from : yes;
                if (blocks[i] != straight || blocks[1 - i] == straight) continue;
                if (fixed(values[i]) || fixed_after(values[i], met)) look(met, values[1 - i]);
                break;
            }
        }
    }
    std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.at > b.at; });
    const auto twice = std::ranges::unique(edits, {}, &Edit::at);
    edits.erase(twice.begin(), twice.end());
    for (const Edit& e : edits) m.t.replace(e.at, e.size, e.text);
    return result;
}
