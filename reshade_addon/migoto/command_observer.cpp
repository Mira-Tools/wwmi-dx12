#include "command_observer.h"
#include "selection_watch.h"
#include "port_api.h"
#include "port_api_internal.h" // LoadDeferredNow
#include "dx12_pipeline.h" // NoteTextureUse
#include "dx12_wrap.h"
#include "prof_core.h"
#include "port_toggles.h" // g_own_command_run
#include "CommandList.h" // the parsed command types the typed observer reads (theirs, unmodified)
#include "IniHandler.h" // MarkPersistentVariableDirty
#include "globals.h"
#include "log.h" // their gLogVerbosity
#include "profiling.h"
#include "Overlay.h" // LogOverlayW
#include "../core/log.h"
#include "../mira/engine/media_port.h"
#include "Mira/KnownCast.h"
#include "Mira/Perf.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstring>
#include <memory>
#include <typeinfo>
#include <vector>

namespace MigotoPort {

CommandObserver& CommandObserverInstance()
{
    static CommandObserver* const instance = new CommandObserver();
    return *instance;
}

CommandObserver& g_command_observer = CommandObserverInstance();

namespace {
thread_local CommandObserverFn t_observer = nullptr;
thread_local void* t_observer_user = nullptr;
// Same thread-locality requirement, same reason: it points at the caller's stack frame.
thread_local TypedCommandObserverFn t_typed = nullptr;
thread_local void* t_typed_user = nullptr;
thread_local bool t_typed_learns = false;
thread_local bool t_typed_waits = false;
thread_local const CommandListCommand* t_running = nullptr;
thread_local bool t_in_store = false;
thread_local uint64_t t_cmd_child = 0;
thread_local bool t_bound_loading = false; // PortApi::BoundLoading
thread_local CustomResource* t_this_loading = nullptr; // CommandObserver::ThisLoading
thread_local bool t_load_copies_now = false; // CommandObserver::SetLoadCopiesNow

bool ClassifyCommand(const CommandListCommand* cmd, ::CommandListState* state, ObservedCmd& o)
{
    if (const RunExplicitCommandList* e = known_cast<const RunExplicitCommandList*>(cmd)) {
        o.kind = ObservedCmd::Kind::RunList;
        o.run_explicit = (const void*)e->command_list_section;
    } else if (const RunLinkedCommandList* r = known_cast<const RunLinkedCommandList*>(cmd)) {
        o.kind = ObservedCmd::Kind::RunList;
        if (r->link) o.run_target = r->link->ini_section.c_str();
    } else if (const ResourceCopyOperation* c = known_cast<const ResourceCopyOperation*>(cmd)) {
        o.kind = ObservedCmd::Kind::ResourceCopy;
        o.dst_type = (int)c->dst.type;
        o.dst_shader = c->dst.shader_type;
        o.dst_slot = !c->dst.slot_expression ? c->dst.slot
            : state                          ? const_cast<ResourceCopyTarget&>(c->dst).ResolveSlot(state)
                                             : UINT_MAX;
        o.dst_custom = state ? (const void*)const_cast<ResourceCopyTarget&>(c->dst).GetCustomResource(state) : nullptr;
        o.src_type = (int)c->src.type;
        o.fixed = !c->dst.custom_resource_pool && !c->dst.pool_dynamic_index_expression;
        o.src_custom = state ? (const void*)const_cast<ResourceCopyTarget&>(c->src).GetCustomResource(state) : nullptr;
    } else {
        return false; // nothing the addon acts on
    }
    return true;
}

const char* TargetName(ResourceCopyTargetType t)
{
    switch (t) {
    case ResourceCopyTargetType::EMPTY: return "null";
    case ResourceCopyTargetType::CONSTANT_BUFFER: return "cb";
    case ResourceCopyTargetType::SHADER_RESOURCE: return "srv";
    case ResourceCopyTargetType::VERTEX_BUFFER: return "vb";
    case ResourceCopyTargetType::INDEX_BUFFER: return "ib";
    case ResourceCopyTargetType::RENDER_TARGET: return "rt";
    case ResourceCopyTargetType::DEPTH_STENCIL_TARGET: return "dsv";
    case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW: return "uav";
    case ResourceCopyTargetType::CUSTOM_RESOURCE: return "Resource";
    case ResourceCopyTargetType::INI_PARAMS: return "IniParams";
    case ResourceCopyTargetType::THIS_RESOURCE: return "this";
    default: return "other";
    }
}

std::string CostKindName(CommandListCommand* c)
{
    if (known_cast<IfCommand*>(c)) return "if";
    if (known_cast<RunExplicitCommandList*>(c)) return "run = CommandList";
    if (known_cast<RunCustomShaderCommand*>(c)) return "run = CustomShader";
    if (known_cast<ParamOverride*>(c)) return "IniParam = expr";
    if (known_cast<VariableAssignment*>(c)) return "$var = expr";
    if (known_cast<DrawCommand*>(c)) return "draw";
    if (known_cast<CheckTextureOverrideCommand*>(c)) return "checktextureoverride";
    if (known_cast<ClearViewCommand*>(c)) return "clear";
    if (const ResourceCopyOperation* rc = known_cast<const ResourceCopyOperation*>(c)) {
        const int opts = (int)rc->options;
        const char* mode = (opts & (int)ResourceCopyOptions::REFERENCE) ? "ref"
            : (opts & (int)ResourceCopyOptions::COPY_DESC)              ? "copy_desc"
            : (opts & (int)ResourceCopyOptions::COPY_MASK)              ? "copy"
                                                                        : "assign";
        return std::string("resource ") + mode + " " + TargetName(rc->src.type) + " -> " + TargetName(rc->dst.type);
    }
    std::string n = typeid(*c).name();
    if (n.rfind("class ", 0) == 0) n.erase(0, 6);
    return n;
}

// Their command list runner without the parts that only act while their profiling or frame-analysis log is on.
bool TheirHooksIdle()
{
    return g_own_command_run && !G->analyse_frame && gLogVerbosity < LogVerbosity::DEBUG &&
        Profiling::mode == Profiling::Mode::NONE && !Mira::Perf::Sampling();
}

// The variables of the expressions of every command, one after the other, while the scripts are loaded.
std::vector<const float*> g_expression_vars;
// Every copy, as their optimiser forgets the lists it went through.
std::vector<ResourceCopyOperation*> g_copies;

void CollectVars(const CommandListEvaluatable* e, bool& only)
{
    if (const auto* operand = known_cast<const CommandListOperand*>(e)) {
        if (operand->type == ParamOverrideType::VARIABLE && operand->var_ftarget)
            g_expression_vars.push_back(operand->var_ftarget);
        else
            only &= operand->type == ParamOverrideType::VALUE;
    } else if (const auto* op = known_cast<const CommandListOperator*>(e)) {
        if (op->lhs) CollectVars(op->lhs.get(), only);
        if (op->rhs) CollectVars(op->rhs.get(), only);
    } else
        only = false;
}

enum class OwnRunKind : uint8_t { None, If, Assign, Lookup };

// One for every command of every Mod, tens of thousands of them: what it writes and reads, and little else.
class ObservedCommand : public CommandListCommand {
public:
    std::shared_ptr<CommandListCommand> inner;
    union {
        const float* sel_var = nullptr; // the variable it writes
        CustomResource* sel_res; // ... or the resource, with `writes_res`
    };
    CustomResource* file = nullptr; // a file texture this copies
    CommandObserver::CmdCost* cost = nullptr; // from its first timed run
    uint32_t vars = 0; // in g_expression_vars
    uint32_t var_count = 0;
    unsigned sel_watch_gen = 0;
    int16_t assign_tag = -1; // of an assignment the assign hook hears of
    OwnRunKind own_run = OwnRunKind::None;
    bool sel_watched = false;
    bool only_vars : 1 = false; // ExpressionReads
    bool relevant : 1 = false; // the typed observer hears of it at all
    bool sel_always : 1 = false;
    bool writes_res : 1 = false;
    bool file_to_slot : 1 = false; // `file` goes into a draw's slot, not somewhere a draw does not sample it
    bool file_to_custom : 1 = false; // ... but into a custom resource, which can wait for the background load
    bool file_to_mesh : 1 = false; // ... but is a draw's vertex or index buffer
    bool to_this : 1 = false; // the copy is `this = ...`
    bool is_run : 1 = false;
    bool is_store : 1 = false;
    bool sounds : 1 = false; // plays, stops or changes a sound, which happens once per frame of the game
    bool unheard : 1 = false; // the observer that learns has no use for it
    bool unheard_post : 1 = false; // ... and none when it runs after the draw
    bool bare : 1 = false; // nothing is to be done around its run but to tell the observers of it

    explicit ObservedCommand(std::shared_ptr<CommandListCommand> c)
        : inner(std::move(c))
    {
        ini_line = inner->ini_line;
        script = inner->script;
        CommandListCommand* ic = inner.get();
        is_run = known_cast<RunExplicitCommandList*>(ic) != nullptr;
        sounds = MiraPort::Sounds(ic);
        if (known_cast<IfCommand*>(ic))
            own_run = OwnRunKind::If;
        else if (typeid(*ic) == typeid(VariableAssignment) && static_cast<VariableAssignment*>(ic)->var)
            own_run = OwnRunKind::Assign;
        else if (typeid(*ic) == typeid(CheckTextureOverrideCommand))
            own_run = OwnRunKind::Lookup;
        if (VariableAssignment* va = known_cast<VariableAssignment*>(ic)) {
            if (va->var) {
                sel_var = &va->var->fval;
                assign_tag = (int16_t)g_command_observer.AssignTag(va->var->name);
            } else {
                sel_always = true;
            }
        } else if (StoreCommand* sc = known_cast<StoreCommand*>(ic)) {
            is_store = true;
            if (sc->var)
                sel_var = &sc->var->fval;
            else
                sel_always = true;
        } else if (known_cast<PoolVariableOperation*>(ic) || known_cast<CopyCommandListCommand*>(ic) ||
            known_cast<SlotRangeCopyOperation*>(ic) || known_cast<PoolRangeCopyOperation*>(ic)) {
            sel_always = true;
        } else if (ResourceCopyOperation* rc = known_cast<ResourceCopyOperation*>(ic)) {
            sel_always = rc->dst.type == ResourceCopyTargetType::POOL || rc->dst.custom_resource_pool ||
                rc->src.custom_resource_pool;
            if (!sel_always && rc->dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE &&
                !rc->dst.pool_dynamic_index_expression) {
                sel_res = rc->dst.GetCustomResource(nullptr);
                writes_res = sel_res != nullptr;
            }
            to_this = rc->dst.type == ResourceCopyTargetType::THIS_RESOURCE;
            if (rc->src.type == ResourceCopyTargetType::CUSTOM_RESOURCE && !rc->src.custom_resource_pool) {
                CustomResource* const src = rc->src.GetCustomResource(nullptr);
                if (src && !src->filename.empty()) {
                    file = src;
                    file_to_slot = to_this ||
                        (rc->dst.type == ResourceCopyTargetType::SHADER_RESOURCE && rc->dst.shader_type != L'c');
                    file_to_custom = rc->dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE;
                    file_to_mesh = rc->dst.type == ResourceCopyTargetType::VERTEX_BUFFER ||
                        rc->dst.type == ResourceCopyTargetType::INDEX_BUFFER;
                }
            }
        }
        relevant = is_run || known_cast<RunLinkedCommandList*>(ic) || known_cast<ResourceCopyOperation*>(ic);
        bare = !is_run && !is_store && !sounds && !sel_always && !sel_var && !to_this &&
            (!file || file_to_mesh); // a mesh buffer is asked for by the command itself
    }
    bool RunOwn(CommandListState* state);
    void RunAsOwn(CommandListState* state);
    void RunWatched(CommandListState* state);
    // The observer that learns is to hear of it in this run.
    bool Told(const CommandListState* state) const
    {
        if (t_typed_waits || !t_typed_learns) return true;
        if (state->post ? unheard_post : unheard) return false;
        // All it asks of a mesh buffer is whether it is there.
        return !file_to_mesh || !HasBuffer(file);
    }
    static bool HasBuffer(const CustomResource* r)
    {
        const WrapResource* const w = r->substantiated && r->resource ? AsWrapResource(r->resource) : nullptr;
        return w && w->dx12;
    }
    void NoteVarWrite(uint32_t before);
    void run(CommandListState* state) override;
    bool optimise(HackerDevice* device) override { return inner->optimise(device); }
    void seal() override
    {
        const CommandListExpression* e = nullptr;
        if (const auto* i = known_cast<const IfCommand*>(inner.get()))
            e = &i->expression;
        else if (auto* rc = known_cast<ResourceCopyOperation*>(inner.get())) {
            e = rc->src.pool_dynamic_index_expression.get();
            g_copies.push_back(rc);
        }
        if (e && e->evaluatable) {
            vars = (uint32_t)g_expression_vars.size();
            bool only = true;
            CollectVars(e->evaluatable.get(), only);
            only_vars = only;
            var_count = (uint32_t)g_expression_vars.size() - vars;
        }
        inner->seal();
    }
    bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override
    {
        return inner->noop(post, ignore_cto_pre, ignore_cto_post);
    }
};

bool RefFileBackedCopy(ResourceCopyOperation* c)
{
    if (!c || c->dst.type != ResourceCopyTargetType::CUSTOM_RESOURCE ||
        c->src.type != ResourceCopyTargetType::CUSTOM_RESOURCE)
        return false;
    if (c->dst.custom_resource_pool || c->src.custom_resource_pool) return false;
    const int opts = (int)c->options;
    const int plain = (int)ResourceCopyOptions::COPY | (int)ResourceCopyOptions::UNLESS_NULL;
    if (!(opts & (int)ResourceCopyOptions::COPY) || (opts & ~plain)) return false;
    CustomResource* src = c->src.GetCustomResource(nullptr, true);
    CustomResource* dst = c->dst.GetCustomResource(nullptr, true);
    if (!src || !dst || src->filename.empty() || src->media) return false; // a video moves on, its copy does not
    const UINT writes =
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT;
    if (dst->bind_flags & writes) return false;
    D3D11_RESOURCE_MISC_FLAG misc = (D3D11_RESOURCE_MISC_FLAG)0;
    if (!src->AddFlags(c->dst.BindFlags(nullptr, &misc), misc, true)) return false; // their own `ref` check
    c->options = (ResourceCopyOptions)((opts & ~(int)ResourceCopyOptions::COPY) | (int)ResourceCopyOptions::REFERENCE);
    logger::write("PORT-REF: '%ls' copies a file-backed texture into a read-only resource -- made a reference",
        c->ini_line.c_str());
    return true;
}

size_t WrapList(CommandList* list)
{
    size_t n = 0;
    if (!list) return 0;
    for (auto& cmd : list->commands) {
        if (!cmd || known_cast<ObservedCommand*>(cmd.get())) continue;
        RefFileBackedCopy(known_cast<ResourceCopyOperation*>(cmd.get()));
        cmd = std::make_shared<ObservedCommand>(cmd);
        ++n;
    }
    return n;
}
} // namespace

void CommandObserver::SetObserver(CommandObserverFn fn, void* user)
{
    t_observer = fn;
    t_observer_user = user;
}

void CommandObserver::SetTypedObserver(TypedCommandObserverFn fn, void* user, bool learns)
{
    t_typed = fn;
    t_typed_user = user;
    t_typed_learns = learns;
    t_typed_waits = false;
}

void CommandObserver::TypedObserverWaits(bool on)
{
    t_typed_waits = on;
}

void CommandObserver::Observe(const wchar_t* ini_line)
{
    if (t_observer && ini_line) t_observer(ini_line, t_observer_user);
}

const wchar_t* CommandObserver::CurrentIniLine() const
{
    return t_running ? t_running->ini_line.c_str() : nullptr;
}

bool CommandObserver::InStore() const
{
    return t_in_store;
}

bool CommandObserver::Active() const
{
    return t_observer != nullptr;
}

bool CommandObserver::Any() const
{
    return t_observer != nullptr || t_typed != nullptr;
}

void CommandObserver::SetRunExplicitHook(bool (*fn)(CommandListCommand*, ::CommandListState*))
{
    run_explicit_hook_ = fn;
}

bool CommandObserver::RunExplicit(CommandListCommand* inner, ::CommandListState* state)
{
    return run_explicit_hook_ && run_explicit_hook_(inner, state);
}

void CommandObserver::SetAssignHook(int (*classify)(const std::wstring&), void (*assigned)(int, float*))
{
    assign_classify_ = classify;
    assigned_ = assigned;
}

int CommandObserver::AssignTag(const std::wstring& name)
{
    return assign_classify_ ? assign_classify_(name) : -1;
}

void CommandObserver::Assigned(int tag, float* var)
{
    if (assigned_) assigned_(tag, var);
}

void CommandObserver::Wrap(CommandList* list)
{
    wrapped_quiet_.fetch_add(WrapList(list), std::memory_order_relaxed);
}

void CommandObserver::WrapAll(std::vector<CommandList*>& lists)
{
    size_t n = 0;
    for (CommandList* list : lists) n += WrapList(list);
    logger::write("PORT-OBSERVE: %zu command(s) in %zu list(s) wrapped for the observer, plus %zu in override "
                  "lists",
        n, lists.size(), wrapped_quiet_.exchange(0, std::memory_order_relaxed));
}

CommandListCommand* CommandObserver::Unwrap(CommandListCommand* cmd)
{
    if (ObservedCommand* o = known_cast<ObservedCommand*>(cmd)) return o->inner.get();
    return cmd;
}

ExpressionReads CommandObserver::Reads(const CommandListCommand* cmd) const
{
    const ObservedCommand* o = known_cast<const ObservedCommand*>(cmd);
    if (!o) return {};
    return { { g_expression_vars.data() + o->vars, o->var_count }, o->only_vars };
}

const std::vector<ResourceCopyOperation*>& CommandObserver::Copies() const
{
    return g_copies;
}

void CommandObserver::ClearBoundLoading()
{
    t_bound_loading = false;
}

bool CommandObserver::BoundLoading() const
{
    return t_bound_loading;
}

void CommandObserver::ClearThisLoading()
{
    t_this_loading = nullptr;
}

CustomResource* CommandObserver::ThisLoading() const
{
    return t_this_loading;
}

void CommandObserver::SetLoadCopiesNow(bool on)
{
    t_load_copies_now = on;
}

CommandObserver::CmdCost* CommandObserver::CostKind(CommandListCommand* c)
{
    const std::string name = CostKindName(c);
    std::lock_guard<std::mutex> l(cost_mutex_);
    for (size_t i = 0; i < cost_names_.size(); ++i)
        if (cost_names_[i] == name) return &costs_[i];
    cost_names_.push_back(name);
    return &costs_.emplace_back();
}

void CommandObserver::CostEnd(CmdCost& c, int64_t t0, uint64_t saved)
{
    const uint64_t el = (uint64_t)(prof_qpc_now() - t0);
    const uint64_t self = el > t_cmd_child ? el - t_cmd_child : 0;
    c.calls.fetch_add(1, std::memory_order_relaxed);
    c.incl.fetch_add(el, std::memory_order_relaxed);
    c.self.fetch_add(self, std::memory_order_relaxed);
    t_cmd_child = saved + el;
}

void CommandObserver::CostMark()
{
    std::lock_guard<std::mutex> l(cost_mutex_);
    cost_base_.assign(costs_.size() * 3, 0);
    for (size_t i = 0; i < costs_.size(); ++i) {
        cost_base_[i * 3 + 0] = costs_[i].calls.load(std::memory_order_relaxed);
        cost_base_[i * 3 + 1] = costs_[i].incl.load(std::memory_order_relaxed);
        cost_base_[i * 3 + 2] = costs_[i].self.load(std::memory_order_relaxed);
    }
}

void CommandObserver::CostReport(FILE* f, int frames)
{
    struct Row {
        std::string name;
        uint64_t calls;
        uint64_t incl;
        uint64_t self;
    };
    std::vector<Row> rows;
    {
        std::lock_guard<std::mutex> l(cost_mutex_);
        for (size_t i = 0; i < costs_.size(); ++i) {
            Row r{ cost_names_[i], costs_[i].calls.load(std::memory_order_relaxed),
                costs_[i].incl.load(std::memory_order_relaxed), costs_[i].self.load(std::memory_order_relaxed) };
            if (i * 3 + 2 < cost_base_.size()) {
                r.calls -= cost_base_[i * 3 + 0];
                r.incl -= cost_base_[i * 3 + 1];
                r.self -= cost_base_[i * 3 + 2];
            }
            if (r.calls) rows.push_back(std::move(r));
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.self > b.self; });
    const double inv = frames > 0 ? 1.0 / frames : 0.0;
    const double ms = 1000.0 / (double)prof_qpc_freq();
    uint64_t total = 0;
    for (const Row& r : rows) total += r.self;
    std::fprintf(f,
        "3DMIGOTO COMMANDS / frame -- time inside each command by kind, all threads (self leaves out the "
        "commands it runs; %.3f ms/frame in all):\n",
        total * ms * inv);
    std::fprintf(f, "  %-44s %9s %10s %12s %10s\n", "kind", "calls/f", "self ms/f", "self us/call", "incl ms/f");
    for (const Row& r : rows)
        std::fprintf(f, "  %-44s %9.1f %10.3f %12.2f %10.3f\n", r.name.c_str(), r.calls * inv, r.self * ms * inv,
            r.self * ms * 1000.0 / (double)r.calls, r.incl * ms * inv);
}

namespace {
// From within a command that ran as own, so the same goes for what it runs.
void RunListUnhooked(CommandList* list, CommandListState* state, bool recursive)
{
    if (!list) return;
    list = list->ResolveCommandList();
    if (state->recursion > MAX_COMMAND_LIST_RECURSION) {
        LogOverlayW(LOG_WARNING, L"Command list recursion limit exceeded! Circular reference?\n - [%ls]\n",
            list->ini_section.c_str());
        return;
    }
    if (recursive) ++state->recursion;
    for (size_t i = 0; i < list->commands.size() && !state->aborted; ++i) {
        CommandListCommand* const command = list->commands[i].get();
        ObservedCommand* const o = known_cast<ObservedCommand*>(command);
        if (!o)
            command->run(state);
        else if (o->own_run != OwnRunKind::None)
            o->RunAsOwn(state);
        else
            o->RunWatched(state);
    }
    if (recursive) --state->recursion;
}

// theirs: invalidate_resolved_resources. What this run resolved for `this` answers for the resource before.
void DropResolved(CommandListState* state)
{
    for (unsigned i = 0; i < state->resolved_count; ++i) state->resolved_resources[i].Release();
    state->resolved_count = 0;
}

bool ObservedCommand::RunOwn(CommandListState* state)
{
    CommandListCommand* const ic = inner.get();
    switch (own_run) {
    case OwnRunKind::If: {
        IfCommand* const c = static_cast<IfCommand*>(ic);
        if (c->expression.evaluate(state))
            RunListUnhooked(state->post ? c->true_commands_post.get() : c->true_commands_pre.get(), state, false);
        else
            RunListUnhooked(state->post ? c->false_commands_post.get() : c->false_commands_pre.get(), state, false);
        return true;
    }
    case OwnRunKind::Assign: {
        VariableAssignment* const c = static_cast<VariableAssignment*>(ic);
        const float orig = c->var->fval;
        c->var->fval = c->expression.evaluate(state);
        if ((c->var->flags & VariableFlags::PERSIST) && c->var->fval != orig) MarkPersistentVariableDirty(c->var);
        return true;
    }
    case OwnRunKind::Lookup: {
        CheckTextureOverrideCommand* const c = static_cast<CheckTextureOverrideCommand*>(ic);
        if (c->target.IsRange()) return false;
        TextureOverrideMatches matches;
        ResourceCopyTarget* const saved_this = state->this_target;
        DropResolved(state);
        state->this_target = &c->target;
        c->target.FindTextureOverrides(state, NULL, &matches);
        if (c->run_pre_and_post_together) {
            const bool saved_post = state->post;
            state->post = false;
            for (size_t i = 0; i < matches.size(); i++)
                RunListUnhooked(&matches[i]->command_list, state, true);
            state->post = true;
            for (size_t i = 0; i < matches.size(); i++)
                RunListUnhooked(&matches[i]->post_command_list, state, true);
            state->post = saved_post;
        } else {
            for (size_t i = 0; i < matches.size(); i++)
                RunListUnhooked(state->post ? &matches[i]->post_command_list : &matches[i]->command_list, state, true);
        }
        DropResolved(state);
        state->this_target = saved_this;
        return true;
    }
    case OwnRunKind::None: break;
    }
    return false;
}

void ObservedCommand::run(CommandListState* state)
{
    if (own_run != OwnRunKind::None && !g_prof_enabled && !t_observer && TheirHooksIdle())
        RunAsOwn(state);
    else
        RunWatched(state);
}

void ObservedCommand::RunAsOwn(CommandListState* state)
{
    const CommandListCommand* const outer = t_running;
    t_running = inner.get();
    uint32_t before = 0;
    if (sel_var) memcpy(&before, sel_var, sizeof before);
    if (!RunOwn(state)) inner->run(state);
    if (assign_tag >= 0) g_command_observer.Assigned(assign_tag, const_cast<float*>(sel_var));
    t_running = outer;
    if (sel_always)
        g_selection_watch.BumpInputs();
    else if (sel_var)
        NoteVarWrite(before);
}

void ObservedCommand::RunWatched(CommandListState* state)
{
    const bool timed = g_prof_enabled;
    if (bare && !timed && !t_observer && !(t_typed && relevant && Told(state))) {
        const CommandListCommand* const outer = t_running;
        t_running = inner.get();
        inner->run(state);
        t_running = outer;
        return;
    }
    if (sounds && g_present_redraw) return;
    uint64_t saved = 0;
    int64_t t0 = 0;
    if (timed) {
        saved = t_cmd_child;
        t_cmd_child = 0;
        t0 = prof_qpc_now();
    }
    if (t_observer) t_observer(inner->ini_line.c_str(), t_observer_user);
    if (t_typed && relevant && Told(state)) {
        ObservedCmd o;
        o.post = state->post;
        if (ClassifyCommand(inner.get(), state, o) && !t_typed(o, t_typed_user) && t_typed_learns && o.fixed)
            (o.post ? unheard_post : unheard) = true;
    }
    const CommandListCommand* const outer = t_running;
    t_running = inner.get();
    uint32_t before = 0;
    if (sel_var && !writes_res) memcpy(&before, sel_var, sizeof before);
    ID3D11Resource* res_before = writes_res ? sel_res->resource : nullptr;
    const bool null_before = writes_res && sel_res->is_null;
    bool src_loading = false;
    if (file && !file_to_slot) {
        const bool waits = file_to_custom && !t_load_copies_now;
        if (waits && !file->substantiated) {
            PortApi::DeferTexture(file);
            if (file->substantiated && !file->resource)
                logger::write("TEXDEFER-COPY %ls: a copy into a mod resource waits for the background load", file->filename.c_str());
        }
        if (waits && !file->resource && PortApi::DeferredPending(file)) {
            t_bound_loading = true;
        } else {
            PortApi::LoadDeferredNow(file);
            NoteTextureUse(file->resource);
        }
    }
    if (file_to_slot) {
        if (!file->substantiated) PortApi::DeferTexture(file);
        NoteTextureUse(file->resource);
        src_loading = !file->resource && PortApi::DeferredPending(file);
        if (src_loading) t_bound_loading = true;
    }
    if (to_this) t_this_loading = src_loading ? file : nullptr;
    ResourceCopyOperation* const held = to_this && state->resource && !state->this_target
        ? static_cast<ResourceCopyOperation*>(inner.get())
        : nullptr;
    DeferredBinding bound;
    if (held) held->deferred = &bound;
    t_in_store = is_store;
    if (!is_run || !g_command_observer.RunExplicit(inner.get(), state)) inner->run(state);
    t_in_store = false;
    if (held) {
        held->deferred = nullptr;
        if (bound.assigned) {
            DropResolved(state);
            *state->resource = bound.resource;
        }
        if (bound.resource) bound.resource->Release();
        if (bound.view) bound.view->Release();
    }
    if (assign_tag >= 0) g_command_observer.Assigned(assign_tag, const_cast<float*>(sel_var));
    t_running = outer;
    if (sel_always)
        g_selection_watch.BumpInputs();
    else if (writes_res) {
        if ((sel_res->resource != res_before || sel_res->is_null != null_before) &&
            g_selection_watch.ResWatched(sel_res))
            g_selection_watch.BumpInputs();
    } else if (sel_var) {
        NoteVarWrite(before);
    }
    if (timed) {
        if (!cost) cost = g_command_observer.CostKind(inner.get());
        g_command_observer.CostEnd(*cost, t0, saved);
    }
}

void ObservedCommand::NoteVarWrite(uint32_t before)
{
    uint32_t after;
    memcpy(&after, sel_var, sizeof after);
    if (after == before) return;
    const unsigned g = g_selection_watch.VarsGen();
    if (g != sel_watch_gen) {
        sel_watched = g_selection_watch.VarWatched(sel_var);
        sel_watch_gen = g;
    }
    if (sel_watched) g_selection_watch.BumpInputs();
}
} // namespace

void WrapObservedCommands(std::vector<CommandList*>& lists)
{
    g_expression_vars.clear();
    g_copies.clear();
    g_command_observer.WrapAll(lists);
}

void ObservedCommandsSealed()
{
    g_expression_vars.shrink_to_fit();
    g_copies.shrink_to_fit();
}

void WrapObservedList(CommandList* list)
{
    g_command_observer.Wrap(list);
}

} // namespace MigotoPort

namespace PortApi {

void ClearBoundLoading()
{
    MigotoPort::g_command_observer.ClearBoundLoading();
}

bool BoundLoading()
{
    return MigotoPort::g_command_observer.BoundLoading();
}

void CommandCostMark()
{
    MigotoPort::g_command_observer.CostMark();
}

void CommandCostReport(FILE* f, int frames)
{
    MigotoPort::g_command_observer.CostReport(f, frames);
}

} // namespace PortApi
