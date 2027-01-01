// Running THEIR ini sections with our draw-path callbacks installed. See port_section.h.
#include "../addon_common.h"
#include "port_section.h"
#include "mod_set.h"
#include "../instrumentation/chain_trace.h" // g_chain_trace -- PortRunSection writes the K8 trace as it runs
#include "../instrumentation/crash_handler.h"
#include "../migoto/dx12_pipeline.h"
#include "../migoto/dx12_context_impl.h" // SrvWriteGen
#include "../migoto/port_api.h"
#include "../migoto/shim_unmet.h"
#include "../core/fold_case.h"

std::vector<CsTrig> g_cs_trigs; // dispatch-bound
std::mutex g_cs_trigs_mtx;
std::shared_ptr<const std::vector<CsTrig>> g_cs_trigs_snap;

namespace {
std::atomic<int> g_chain_budget{ 400 };

struct ComponentSections : SetState { // under the engine lock
    std::vector<std::vector<std::unique_ptr<PortApi::NamedSection>>> by_mod; // and component
};
} // namespace

PortApi::NamedSection& PortComponentSection(
    int mod_id, int comp_index, const std::wstring& tail, const std::wstring& ns)
{
    static PortApi::NamedSection none;
    if (ns.empty() || tail.empty() || mod_id < 0 || comp_index < 0) return none;
    PortApi::EngineScope engine; // outermost, as everywhere: ResolveSection takes it again inside
    auto& by_mod = CurrentSet().State<ComponentSections>().by_mod;
    if ((size_t)mod_id >= by_mod.size()) by_mod.resize((size_t)mod_id + 1);
    auto& by_comp = by_mod[(size_t)mod_id];
    if ((size_t)comp_index >= by_comp.size()) by_comp.resize((size_t)comp_index + 1);
    std::unique_ptr<PortApi::NamedSection>& section = by_comp[(size_t)comp_index];
    if (!section) {
        wchar_t buf[512] = {};
        PortApi::ResolveSection(ns.c_str(), nullptr, tail.c_str(), buf, std::size(buf));
        section = std::make_unique<PortApi::NamedSection>();
        section->name = buf;
    }
    return *section;
}

bool PortRunSection(PortApi::NamedSection& section, PortHooks& hk, PortApi::DrawInfo di, bool& skip_orig)
{
    const std::wstring& fq_section = section.name;
#define PORT_STAGE(n, msg) \
    do { \
        static std::atomic<bool> _s{ false }; \
        if (!_s.load(std::memory_order_relaxed) && !_s.exchange(true)) \
            logger::write("PORTDRAW stage %d: %s", (n), (msg)); \
    } while (0)
    PORT_STAGE(1, "entered PortRunSection");
    PortApi::ClearBoundLoading();

    struct Ctx {
        const std::wstring& fq; // the section being executed, for the K8 trace
        PortHooks* hk;
        const PortApi::DrawInfo& di; // srv_gen_at_entry, set by RunSectionByName under its lock
        bool vb0_unmet = false; // positions or indices bound from a [Resource*] with no DX12 object yet
        bool ib_unmet = false;
        std::wstring unmet_res; // the last such resource, for the log
        unsigned suppressed = 0; // draws not issued because of it
        bool in_this = false; // a `this =` began, and what it writes up to the next command is its own
        uint32_t this_from = 0; // the write generation then
        void OpenThis()
        {
            PortApi::SendHeldBinds();
            this_from = MigotoPort::SrvWriteGen();
            in_this = true;
            Wait();
        }
        // The next command ends a `this =`, and the next bind may be the one that was missing.
        void Wait() const { PortApi::TypedObserverWaits(in_this || vb0_unmet || ib_unmet); }
        void CloseThis()
        {
            if (!in_this) return;
            in_this = false;
            Wait();
            PortApi::SendHeldBinds();
            const uint32_t now = MigotoPort::SrvWriteGen();
            if (now == this_from) return;
            PortHooks::ThisWrites& to = hk->by_this;
            static_assert(std::size(to.gen) == MigotoPort::kMaxSRV);
            if (!to.any) std::fill(std::begin(to.gen), std::end(to.gen), 0u);
            to.any = true;
            const MigotoPort::PipeState& st = MigotoPort::State();
            const int ps = MigotoPort::StageIndex('p');
            MigotoPort::ForEachWrittenSrv(st, ps, this_from, now, [&](unsigned r) { to.gen[r] = st.srv_gen[ps][r]; });
        }
    } ctx{ fq_section, &hk, di };

    const bool chain_lines =
        logger::enabled(1) && (g_chain_budget.load(std::memory_order_relaxed) > 0 || t_trace_binds);
    if (g_chain_trace.IsOpen() || chain_lines)
        PortApi::SetCommandObserver(
            [](const wchar_t* line, void* user) {
                Ctx* c = (Ctx*)user;
                g_chain_trace.Line("RunCommandList", c->fq.c_str(), line);
                if (logger::enabled(1)) {
                    if (g_chain_budget.fetch_sub(1) > 0 || t_trace_binds) {
                        std::wstring cns;
                        if (line && line[0] == L'[') {
                            const wchar_t* close = wcschr(line, L']');
                            if (close) {
                                std::wstring sec(line + 1, close);
                                const size_t a = sec.find(L'\\');
                                const size_t b = sec.rfind(L'\\');
                                if (a != std::wstring::npos && b != std::wstring::npos && b > a)
                                    cns = sec.substr(a + 1, b - a - 1);
                            }
                        }
                        logger::write("CHAIN  %-58ls | mod_enabled=%g object_detected=%g state_id=%g | "
                                      "vg_offset=%g vg_count=%g scale=%g",
                            line ? line : L"(null)",
                            cns.empty() ? -9.f : PortApi::GetVarNs(cns.c_str(), L"mod_enabled", -9.f),
                            cns.empty() ? -9.f : PortApi::GetVarNs(cns.c_str(), L"object_detected", -9.f),
                            cns.empty() ? -9.f : PortApi::GetVarNs(cns.c_str(), L"state_id", -9.f),
                            PortApi::GetVarNs(L"WWMIv1", L"vg_offset", -1.f),
                            PortApi::GetVarNs(L"WWMIv1", L"vg_count", -1.f),
                            PortApi::GetVarNs(L"WWMIv1", L"custom_mesh_scale", -1.f));
                    }
                }
            },
            &ctx);

    PortApi::SetTypedObserver(
        [](const PortApi::ObservedCommand& oc, void* user) -> bool {
            Ctx* c = (Ctx*)user;
            c->CloseThis();
            if (oc.kind == PortApi::ObservedCommand::Kind::ResourceCopy && oc.dst_is_this) {
                c->OpenThis();
                return true;
            }
            if (oc.post) return false;

            if (oc.kind == PortApi::ObservedCommand::Kind::RunList) {
                if (!oc.run_target) return false;
                if (wcsncmp(oc.run_target, L"customshader", 12) == 0) {
                    if (c->hk->cs_enter) c->hk->cs_enter(std::wstring(), std::wstring(oc.run_target));
                    return true;
                }
                if (!wcsstr(oc.run_target, L"rabbitfx")) return false;
                if (c->hk->run_cmd) c->hk->run_cmd(std::wstring(), std::wstring(oc.run_target));
                return true;
            }
            if (oc.kind != PortApi::ObservedCommand::Kind::ResourceCopy) return false;

            if (oc.dst_is_srv) return false; // `ps-tN = <resource|null>`: not a geometry bind, nothing applies it
            if (oc.dst_is_vb || oc.dst_is_ib) {
                const wchar_t* const name = oc.src_is_custom && !PortApi::CustomResourceDx12(oc.src_custom)
                    ? PortApi::CustomResourceName(oc.src_custom)
                    : nullptr;
                const bool unmet = name != nullptr;
                if (unmet) {
                    MigotoPort::g_shim_unmet.Note(oc.dst_is_ib ? L"ib = <resource with no DX12 object>"
                                                               : L"vbN = <resource with no DX12 object>",
                        name);
                    c->unmet_res = name;
                }
                if (oc.dst_is_ib)
                    c->ib_unmet = unmet;
                else if (oc.dst_slot == 0)
                    c->vb0_unmet = unmet;
                c->Wait();
                return true;
            }
            // A hand-over into a [Resource*] section -- how RabbitFX passes its GlowMap and base maps.
            if (!oc.dst_is_custom || !oc.dst_resource || !wcsstr(oc.dst_resource, L"rabbitfx")) return false;
            if (c->hk->resource_ref) {
                const wchar_t* const name = PortApi::CustomResourceName(oc.src_custom);
                c->hk->resource_ref(std::wstring(oc.dst_resource), name ? std::wstring(name) : std::wstring());
            }
            return true;
        },
        &ctx, /*learns*/ true);

    PortApi::SetDrawCallback(
        [](const PortApi::ModDraw& d, void* user) {
            Ctx* c = (Ctx*)user;
            c->CloseThis();
            c->hk->srv_gen0 = c->di.srv_gen_at_entry;
            if (c->vb0_unmet || (d.indexed && c->ib_unmet))
                ++c->suppressed;
            else if (c->hk->draw)
                c->hk->draw(d.ForSection(c->di));
        },
        &ctx);

    PORT_STAGE(2, "callbacks installed, about to run their section");
    CrashHandler::ScopedContext crumb(fq_section.c_str());
    const bool ran = PortApi::RunSectionThenPost(section, &di);
    PORT_STAGE(3, "their section returned");

    PortApi::SetCommandObserver(nullptr, nullptr);
    g_chain_trace.SyncGlobalObserver();
    PortApi::SetTypedObserver(nullptr, nullptr);
    PortApi::SetDrawCallback(nullptr, nullptr);

    // `handling = skip` comes back on the draw info, not as an event.
    if (ctx.suppressed && logger::enabled(1) && LogBudget("GEOM-UNMET", fq_section, 1))
        logger::write(
            "GEOM-UNMET '%ls': %u draw(s) withheld -- '%ls' has no DX12 object yet (a shapekey pass not run?); "
            "the game's own draw is kept until it does",
            fq_section.c_str(), ctx.suppressed, ctx.unmet_res.c_str());
    if (di.skip && !ctx.suppressed) {
        skip_orig = true;
        if (hk.handling_skip) hk.handling_skip();
    }
    PORT_STAGE(4, "PortRunSection complete");
#undef PORT_STAGE
    return ran;
}

bool LogBudget(const char* tag, const std::wstring& ns, int limit)
{
    static std::mutex m;
    static std::unordered_map<std::wstring, int> seen;
    std::wstring k;
    for (const char* t = tag; *t; ++t) k += (wchar_t)(unsigned char)*t; // tags are ASCII literals
    k += L'|';
    for (wchar_t c : ns) k += LowerCase(c);
    std::lock_guard<std::mutex> l(m);
    int& n = seen[k];
    if (n >= limit) return false;
    ++n;
    return true;
}
