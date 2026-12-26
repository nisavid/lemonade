#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>

#include "lemon/residency/profiling_transaction.h"

namespace lemon {

class Router;

// Admits residency profiling only while lemond is serving. A listener rebind, a backend
// hot-swap and a shutdown each close the gate, abort the running capture, and wait for it to
// release the Router; evidence captured across such a change is discarded.
class ResidencyProfilingGate {
public:
    // Keeps profiling out until it is destroyed, then reopens the gate unless another lifecycle
    // change began meanwhile. Not held when the caller is the capture thread, which cannot wait
    // for its own Router lease to end.
    class Suspension {
    public:
        Suspension(Suspension&& other) noexcept;
        Suspension(const Suspension&) = delete;
        Suspension& operator=(const Suspension&) = delete;
        Suspension& operator=(Suspension&&) = delete;
        ~Suspension();

        bool held() const { return gate_ != nullptr; }

    private:
        friend class ResidencyProfilingGate;
        Suspension() = default;
        Suspension(ResidencyProfilingGate* gate, std::unique_lock<std::mutex> transition,
                   bool reopen, std::uint64_t epoch)
            : gate_(gate), transition_(std::move(transition)), reopen_(reopen), epoch_(epoch) {}

        ResidencyProfilingGate* gate_ = nullptr;
        std::unique_lock<std::mutex> transition_;
        bool reopen_ = false;
        std::uint64_t epoch_ = 0;
    };

    // lifecycle_changing reports a change that was requested but has not closed the gate yet,
    // such as one requested by a signal handler. It must not block.
    explicit ResidencyProfilingGate(Router& router,
                                    residency::ProfilingTransactionOptions options = {},
                                    std::function<bool()> lifecycle_changing = {});

    // The gate starts closed. Opening it after shut_down() does nothing.
    void open();

    // Refuses new captures and aborts the running one, without waiting for it.
    void close();

    // close(), then waits until no capture holds the Router. Returns false without waiting when
    // the caller is the capture thread.
    bool close_and_drain();

    // close_and_drain(), and never opens again.
    bool shut_down();

    [[nodiscard]] Suspension suspend();

    // before_handoff sees the transaction's own result before the lifecycle check.
    residency::ProfilingTransactionResult run(
        residency::ProfilingTransactionContext context,
        residency::ProfilingTransaction::Capture capture,
        std::atomic<bool>* cancel = nullptr,
        const std::function<void(const residency::ProfilingTransactionResult&)>& before_handoff = {});

private:
    class Admission;

    void close_locked();
    bool drain();
    bool lifecycle_changed(std::uint64_t epoch) const;
    bool change_requested() const { return lifecycle_changing_ && lifecycle_changing_(); }

    residency::ProfilingTransaction transaction_;
    std::function<bool()> lifecycle_changing_;

    // Serializes open, drain and suspension, so none of them sees another half done. Taken
    // before mutex_.
    std::mutex transition_mutex_;

    std::mutex mutex_;
    std::condition_variable drained_;
    std::size_t admissions_ = 0;
    // Written under mutex_; a running capture polls them without it.
    std::atomic<bool> open_{false};
    std::atomic<std::uint64_t> epoch_{0};
    bool shut_down_ = false;
};

} // namespace lemon
