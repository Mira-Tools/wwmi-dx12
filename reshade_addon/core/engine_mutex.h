#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <intrin.h>
#pragma comment(lib, "synchronization.lib") // WaitOnAddress

// The lock of the engine, which a thread may take again while it holds it. Several threads of the game record the
// passes of one character at a time, and each of their draws holds it for a few microseconds: putting a thread to
// sleep and waking it takes longer than that, so one that finds it taken looks again for a while first.
class EngineMutex {
public:
    constexpr EngineMutex() = default;
    EngineMutex(const EngineMutex&) = delete;
    EngineMutex& operator=(const EngineMutex&) = delete;

    void lock()
    {
        const DWORD me = GetCurrentThreadId();
        if (owner_.load(std::memory_order_relaxed) != me) { // only this thread can have put its own number there
            uint32_t was = kFree;
            if (!state_.compare_exchange_strong(was, kHeld, std::memory_order_acquire)) Wait();
            owner_.store(me, std::memory_order_relaxed);
        }
        ++depth_;
    }
    void unlock()
    {
        if (--depth_) return;
        owner_.store(0, std::memory_order_relaxed);
        if (state_.exchange(kFree, std::memory_order_release) == kSlept) WakeByAddressSingle(&state_);
    }

private:
    enum : uint32_t { kFree, kHeld, kSlept }; // kSlept: held, and a thread may sleep until it is free
    static constexpr int kLooks = 400; // a few dozen microseconds

    __declspec(noinline) void Wait()
    {
        for (int i = 0; i < kLooks; ++i) {
            uint32_t was = state_.load(std::memory_order_relaxed);
            if (was == kFree && state_.compare_exchange_weak(was, kHeld, std::memory_order_acquire)) return;
            for (int k = 0; k < 4; ++k) _mm_pause();
        }
        while (state_.exchange(kSlept, std::memory_order_acquire) != kFree) {
            uint32_t slept = kSlept;
            WaitOnAddress(&state_, &slept, sizeof slept, INFINITE);
        }
    }

    std::atomic<uint32_t> state_{ kFree };
    std::atomic<DWORD> owner_{ 0 }; // 0 = none
    uint32_t depth_ = 0; // the owner's
};
