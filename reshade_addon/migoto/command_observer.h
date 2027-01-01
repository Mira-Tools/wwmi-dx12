#pragma once
// Every parsed command of their lists runs wrapped: the add-on's observers hear of it, a trace collects the leaves
// a section ran, a selection input it writes bumps the generation, and its cost is tallied by kind.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

class CommandList;
class CommandListCommand;
class CommandListState;
class CustomResource;
class ResourceCopyOperation;

namespace MigotoPort {

typedef void (*CommandObserverFn)(const wchar_t* ini_line, void* user);

struct ObservedCmd {
    enum class Kind { Other, RunList, ResourceCopy };
    Kind kind = Kind::Other;
    bool post = false;
    const wchar_t* run_target = nullptr; // linked list: ini_section, directly available
    const void* run_explicit = nullptr; // explicit list: ExplicitCommandListSection*, name resolved upstream
    int dst_type = 0;
    wchar_t dst_shader = 0;
    unsigned dst_slot = 0;
    const void* dst_custom = nullptr;
    int src_type = 0;
    const void* src_custom = nullptr;
    bool fixed = true; // all but src_custom and dst_slot is the same each time the command runs
};

// False: this command, which is `fixed`, is nothing to this observer whenever it runs.
typedef bool (*TypedCommandObserverFn)(const ObservedCmd& cmd, void* user);

// What the condition of an `if`, or the index into the pool a copy reads, is made of. Noted before their optimiser is
// done: it turns the expression into steps nothing can be read from.
struct ExpressionReads {
    std::span<const float* const> vars;
    bool only_vars = false; // and numbers
};

class CommandObserver {
public:
    struct CmdCost {
        std::atomic<uint64_t> calls{ 0 };
        std::atomic<uint64_t> incl{ 0 };
        std::atomic<uint64_t> self{ 0 };
    };

    void SetObserver(CommandObserverFn fn, void* user);
    // `learns`: what the observer answers is kept with the command, and it is not told of one that is nothing to it
    // again, nor of a mesh buffer bound that has its DX12 object. For one observer alone, as there is one answer.
    void SetTypedObserver(TypedCommandObserverFn fn, void* user, bool learns);
    void TypedObserverWaits(bool on); // ... but of the next command, whichever it is
    void Observe(const wchar_t* ini_line);
    // The ini line of the command this thread is running, or null between commands (COPY-WHAT names its copy).
    const wchar_t* CurrentIniLine() const;
    bool InStore() const; // ... and it is a `store`
    bool Active() const;
    bool Any() const;

    // `run = CommandList...`: the hook runs the target list itself and returns true, or returns false to leave it to theirs.
    void SetRunExplicitHook(bool (*fn)(CommandListCommand* inner, ::CommandListState* state));
    bool RunExplicit(CommandListCommand* inner, ::CommandListState* state);
    // `$var = ...`: `classify` tags a variable as its assignment is wrapped (-1 = not watched); `assigned` hears of a
    // tagged one once the assignment has written it, and may write it again.
    void SetAssignHook(int (*classify)(const std::wstring& name), void (*assigned)(int tag, float* var));
    int AssignTag(const std::wstring& name);
    void Assigned(int tag, float* var);

    void Wrap(CommandList* list);
    void WrapAll(std::vector<CommandList*>& lists);
    CommandListCommand* Unwrap(CommandListCommand* cmd);
    ExpressionReads Reads(const CommandListCommand* cmd) const;
    // The resource copies of every list of this load. Engine lock.
    const std::vector<ResourceCopyOperation*>& Copies() const;

    // This thread's section run bound a slot to a texture still loading in the background. Cleared as a run starts.
    void ClearBoundLoading();
    bool BoundLoading() const;
    // ... and the texture its last `this =` assigned while that texture was still loading, else null.
    void ClearThisLoading();
    CustomResource* ThisLoading() const;
    // While set on this thread, a copy from a file into a mod resource loads the file on the spot.
    void SetLoadCopiesNow(bool on);

    CmdCost* CostKind(CommandListCommand* c);
    void CostEnd(CmdCost& c, int64_t t0, uint64_t saved);
    void CostMark();
    void CostReport(FILE* f, int frames);

private:
    bool (*run_explicit_hook_)(CommandListCommand*, ::CommandListState*) = nullptr;
    int (*assign_classify_)(const std::wstring&) = nullptr;
    void (*assigned_)(int, float*) = nullptr;
    std::atomic<size_t> wrapped_quiet_{ 0 };
    std::mutex cost_mutex_;
    std::deque<CmdCost> costs_;
    std::vector<std::string> cost_names_;
    std::vector<uint64_t> cost_base_;
};
// Order-safe for static initializers in other files; g_command_observer is the same object for everyone else.
CommandObserver& CommandObserverInstance();
extern CommandObserver& g_command_observer;

// Their IniHandler (port_ini.cpp) and Override (port_override.cpp) wrap the lists they build through these.
void WrapObservedCommands(std::vector<CommandList*>& lists);
void ObservedCommandsSealed(); // their optimiser is done with them
void WrapObservedList(CommandList* list);

} // namespace MigotoPort
