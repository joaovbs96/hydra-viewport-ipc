// Raises the calling thread one priority step while a render is unconverged (Windows only).
// The GL driver yields with SwitchToThread during large uploads; at normal priority every yield can hand the core to a render worker.
#pragma once
#ifdef _WIN32
#include <windows.h>
#endif

class HostThreadPriority {
public:
    HostThreadPriority() = default;
    HostThreadPriority(HostThreadPriority const &) = delete;
    HostThreadPriority &operator=(HostThreadPriority const &) = delete;
    ~HostThreadPriority() { Set(false); }

    // Raises the calling thread when `active` and it is at normal priority; restores it otherwise. Call from one thread.
    void Set(bool active)
    {
#ifdef _WIN32
        if (active == _raised) return;
        HANDLE const t = GetCurrentThread();
        if (active) {
            if (GetThreadPriority(t) != THREAD_PRIORITY_NORMAL) return;
            _raised = SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL) != 0;
        } else {
            if (GetThreadPriority(t) == THREAD_PRIORITY_ABOVE_NORMAL) SetThreadPriority(t, THREAD_PRIORITY_NORMAL);
            _raised = false;
        }
#else
        (void)active;
#endif
    }

private:
    [[maybe_unused]] bool _raised = false;
};
