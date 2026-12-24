#include "lemon/server/residency_profiling_gate.h"

#include <utility>

#include "lemon/router.h"

namespace lemon {

using residency::ProfilingTransactionResult;
using residency::ProfilingTransactionStatus;

// One caller between its admission and its result.
class ResidencyProfilingGate::Admission {
public:
    explicit Admission(ResidencyProfilingGate& gate) : gate_(gate) {}
    Admission(const Admission&) = delete;
    Admission& operator=(const Admission&) = delete;

    ~Admission() {
        if (!held_) return;
        std::lock_guard<std::mutex> lock(gate_.mutex_);
        release_locked();
    }

    void release_locked() {
        held_ = false;
        --gate_.admissions_;
        gate_.drained_.notify_all();
    }

private:
    ResidencyProfilingGate& gate_;
    bool held_ = true;
};

ResidencyProfilingGate::Suspension::Suspension(Suspension&& other) noexcept
    : gate_(std::exchange(other.gate_, nullptr)),
      transition_(std::move(other.transition_)),
      reopen_(other.reopen_),
      epoch_(other.epoch_) {}

ResidencyProfilingGate::Suspension::~Suspension() {
    if (!gate_ || !reopen_) return;
    std::lock_guard<std::mutex> lock(gate_->mutex_);
    if (gate_->epoch_ == epoch_ && !gate_->change_requested()) gate_->open_ = true;
}

ResidencyProfilingGate::ResidencyProfilingGate(Router& router,
                                               residency::ProfilingTransactionOptions options,
                                               std::function<bool()> lifecycle_changing)
    : transaction_(router, std::move(options)),
      lifecycle_changing_(std::move(lifecycle_changing)) {}

void ResidencyProfilingGate::open() {
    std::lock_guard<std::mutex> transition(transition_mutex_);
    std::lock_guard<std::mutex> lock(mutex_);
    if (!shut_down_ && !change_requested()) open_ = true;
}

void ResidencyProfilingGate::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    close_locked();
}

void ResidencyProfilingGate::close_locked() {
    open_ = false;
    ++epoch_;
    transaction_.request_abort(residency::ProfilingAbortReason::Restarted);
}

bool ResidencyProfilingGate::close_and_drain() {
    if (transaction_.running_on_current_thread()) {
        close();
        return false;
    }
    std::lock_guard<std::mutex> transition(transition_mutex_);
    close();
    return drain();
}

bool ResidencyProfilingGate::shut_down() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shut_down_ = true;
    }
    return close_and_drain();
}

// An admitted caller may not have entered the transaction yet, so wait for the admissions
// first.
bool ResidencyProfilingGate::drain() {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        drained_.wait(lock, [this] { return admissions_ == 0; });
    }
    return transaction_.wait_for_idle();
}

ResidencyProfilingGate::Suspension ResidencyProfilingGate::suspend() {
    if (transaction_.running_on_current_thread()) {
        close();
        return Suspension();
    }
    std::unique_lock<std::mutex> transition(transition_mutex_);
    bool reopen = false;
    std::uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reopen = open_ && !change_requested();
        close_locked();
        epoch = epoch_;
    }
    drain();
    return Suspension(this, std::move(transition), reopen, epoch);
}

bool ResidencyProfilingGate::lifecycle_changed(std::uint64_t epoch) const {
    return !open_ || epoch_ != epoch || change_requested();
}

ProfilingTransactionResult ResidencyProfilingGate::run(
    residency::ProfilingTransactionContext context,
    residency::ProfilingTransaction::Capture capture,
    std::atomic<bool>* cancel,
    const std::function<void(const ProfilingTransactionResult&)>& before_handoff) {
    std::uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!open_ || change_requested()) {
            ProfilingTransactionResult refused;
            refused.status = ProfilingTransactionStatus::Restarted;
            refused.diagnostic = "server lifecycle is not accepting profiling";
            return refused;
        }
        epoch = epoch_;
        ++admissions_;
    }
    Admission admission(*this);

    ProfilingTransactionResult result;
    try {
        result = transaction_.run(std::move(context), std::move(capture), cancel,
                                  [this, epoch] { return lifecycle_changed(epoch); });
        if (before_handoff) before_handoff(result);
    } catch (...) {
        result = ProfilingTransactionResult{};
        result.status = ProfilingTransactionStatus::Failed;
        result.diagnostic = "profiling transaction failed";
    }

    // The check and the release are one step, so a change that starts later waits for this
    // result to be final.
    std::lock_guard<std::mutex> lock(mutex_);
    if (lifecycle_changed(epoch)) {
        result.status = ProfilingTransactionStatus::Restarted;
        result.diagnostic = "profiling lifecycle changed before publication";
    } else if (result.status == ProfilingTransactionStatus::Accepted &&
               !result.evidence.has_value()) {
        result.status = ProfilingTransactionStatus::InvalidEvidence;
        result.diagnostic = "profiling transaction returned no evidence";
    }
    if (result.status != ProfilingTransactionStatus::Accepted) result.evidence.reset();
    admission.release_locked();
    return result;
}

} // namespace lemon
