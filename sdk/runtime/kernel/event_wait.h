#pragma once
#include "kernel/kernel.h"

namespace kernel {

// Opt-in execution-continuation primitive. No guest export uses this yet.
// Only an unnamed, stamped, guest-backed Event with no other waiters is supported.
// Callers must quiesce direct guest header writes and restore guest memory before
// rebinding in a fresh process. This does not snapshot handles, threads or APCs.
enum class EventWaitPhase : uint32_t { Pending = 1, Ready, Delivered };
struct EventWaitSnapshot {
    uint32_t version = 1;
    uint32_t guest = 0;
    uint32_t serial = 0;
    uint64_t operation = 0;
    uint32_t notification = 0;
    uint32_t signal = 0;
    EventWaitPhase phase = EventWaitPhase::Pending;
    uint32_t result = kPending;
    uint32_t infinite = 0;
    int64_t remaining_ns = 0;
};

int64_t EventWaitNowNs();

// Stable address while armed: the dispatcher owns a non-owning registration.
// Destroy/cancel the token before tearing down the kernel or guest mapping.
class EventWaitToken {
public:
    EventWaitToken() = default;
    ~EventWaitToken();
    EventWaitToken(const EventWaitToken&) = delete;
    EventWaitToken& operator=(const EventWaitToken&) = delete;
    EventWaitToken(EventWaitToken&&) = delete;
    EventWaitToken& operator=(EventWaitToken&&) = delete;

    // Relative nonpositive 100ns timeout, or INT64_MAX for infinite. No alertable
    // waits, absolute deadlines, multiple objects or unbound host events.
    bool Begin(uint32_t guest, int64_t timeout_100ns, int64_t now_ns = EventWaitNowNs());
    bool Poll(int64_t now_ns = EventWaitNowNs());
    bool Capture(EventWaitSnapshot& out, int64_t now_ns = EventWaitNowNs());
    // Existing binding must match. rebind requires an absent binding and exact
    // restored stamped header; it never replaces a live/unknown object.
    bool Restore(const EventWaitSnapshot& saved, bool rebind = false, int64_t now_ns = EventWaitNowNs());
    bool TakeResult(uint32_t& result);
    void Cancel() noexcept;

private:
    friend int32_t SetEventLocked(Object&);
    bool ValidLocked() const;
    void SignalLocked();
    void AdvanceLocked(int64_t now_ns);
    ObjectRef object_;
    EventWaitSnapshot state_;
    int64_t deadline_ = 0;
    int64_t last_now_ = 0;
};

}  // namespace kernel
