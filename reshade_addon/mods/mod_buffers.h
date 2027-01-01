#pragma once
// The buffers a mod ships in files (its geometry, weights and shape keys), in video memory only while its character is
// about. They are read when the character is first drawn, between two frames, and the game's own draw stays until they
// are in; those of a character gone from the screen go again, longest unseen first, once they are more than
// kKeepBytes together or mod textures are short of memory. What a mod computes for itself is not touched.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include "../core/worker_thread.h"

struct GeoMod;
class ModSet;

class ModBuffers {
public:
    enum State : uint8_t { kOut, kAsked, kReading, kRead, kSent, kIn };

    // Drawing threads, before a unit's section runs: false = not in yet, and asked for.
    bool Ready(GeoMod& unit, int id);
    // Present thread, with a list of ours open: loads what was asked for, and lets go. `now_ms`: GetTickCount64.
    void Tick(uint64_t now_ms);
    // ... and that list is submitted: what it uploads is there for every list the game submits from here on.
    void Submitted();
    // A set just built takes over from `prev`: the units on screen there are loaded with it, not after it.
    void CarryOver(ModSet& next, ModSet* prev);
    void Stop();

    struct Totals {
        unsigned units = 0; // loaded
        uint64_t bytes = 0;
        unsigned loads = 0; // this session
        unsigned let_go = 0;
    };
    Totals Now() const;

private:
    struct Key {
        unsigned set;
        int unit;
        bool operator==(const Key&) const = default;
    };
    struct Loaded {
        Key key;
        uint64_t bytes;
        uint64_t seen_ms;
    };
    struct Job {
        Key key;
        std::vector<std::wstring> files;
    };
    void Load(GeoMod& unit, Key key, uint64_t now_ms);
    void LetGo(uint64_t now_ms);
    void Read(Key key, const GeoMod& unit);
    void Run(); // the reading thread

    std::mutex mutex_; // guards asked_, jobs_, read_, stop_
    std::vector<Key> asked_;
    std::deque<Job> jobs_;
    std::vector<Key> read_;
    bool stop_ = false;
    std::atomic<bool> any_{ false }; // something in asked_ or read_
    std::condition_variable cv_;
    WorkerThread thread_;
    // The present thread's:
    std::deque<Key> ready_; // read, waiting for a frame with room
    std::vector<Key> sent_; // uploaded by the list being built
    std::vector<Loaded> loaded_;
    uint64_t sweep_ms_ = 0;
    std::atomic<unsigned> units_{ 0 };
    std::atomic<uint64_t> bytes_{ 0 };
    std::atomic<unsigned> loads_{ 0 };
    std::atomic<unsigned> let_go_{ 0 };
};
extern ModBuffers g_mod_buffers;
