#include "lemon/jobs/job_manager.h"

#include "lemon/jobs/job_expr.h"
#include "lemon/jobs/job_graph.h"
#include "lemon/jobs/job_media_limits.h"
#include "lemon/utils/path_utils.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <set>

namespace fs = std::filesystem;

namespace lemon {
namespace jobs {

namespace {

constexpr size_t kMaxJobs = 50;
constexpr size_t kMaxJobKeptBytes = 256u * 1024u * 1024u;
constexpr size_t kMaxErrorBytes = 4096;
// Keeps an interrupted job's record apart from one a client interrupted.
constexpr const char* kStoppedError = "server stopped while the job was active";

std::string iso_now() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &t);
#else
    gmtime_r(&t, &tm_utc);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    return buf;
}

bool is_terminal(JobStatus s) {
    return s == JobStatus::Completed || s == JobStatus::Failed;
}

StepRecord* find_step(Job& job, const std::string& id) {
    for (auto& s : job.steps)
        if (s.id == id) return &s;
    return nullptr;
}

int step_index(const Job& job, const std::string& id) {
    for (int i = 0; i < (int)job.steps.size(); ++i)
        if (job.steps[i].id == id) return i;
    return -1;
}

size_t counted(const json& value) {
    SizeBudget all(std::numeric_limits<size_t>::max());
    all.take(value);
    return std::numeric_limits<size_t>::max() - all.left();
}

size_t count_kept(const Job& job) {
    size_t bytes = counted(job.name) + counted(job.inputs);
    for (const auto& s : job.steps) {
        // Any step may get an error text later.
        bytes += kMaxErrorBytes + counted(s.id) + counted(s.op) + counted(s.params) + counted(s.extract)
                 + counted(s.when) + counted(s.on_done) + counted(s.on_fail);
        for (const auto& c : s.branch) bytes += counted(c.to_json());
        if (!s.output.empty()) bytes += counted(s.output);
    }
    for (auto it = job.context.begin(); it != job.context.end(); ++it)
        bytes += counted(it.key()) + counted(it.value());
    return bytes;
}

std::string kept_limit_error(const std::string& who, size_t limit) {
    return who + " must not keep more than " + std::to_string(limit / (1024 * 1024))
           + " MiB of inputs, steps, outputs, and extracts";
}

std::string kept_error(std::string text) {
    const bool cut = text.size() > kMaxErrorBytes;
    if (cut) text.resize(kMaxErrorBytes);
    text = json::parse(json(text).dump(-1, ' ', false, json::error_handler_t::replace)).get<std::string>();
    if (!cut && text.size() <= kMaxErrorBytes) return text;
    size_t end = std::min(text.size(), kMaxErrorBytes - 3);
    while (end > 0 && ((unsigned char)text[end] & 0xC0) == 0x80) --end;
    text.resize(end);
    return text + "...";
}

std::string next_after_success(const Job& job, const StepRecord& from, SizeBudget& references) {
    for (const Case& c : from.branch)
        if (eval_condition(c.when, job.context, references)) return c.goto_id;
    if (!from.on_done.empty()) return from.on_done;
    const int idx = step_index(job, from.id);
    if (idx >= 0 && idx + 1 < (int)job.steps.size()) return job.steps[idx + 1].id;
    return "";
}

std::string next_in_list(const Job& job, const std::string& id) {
    const int idx = step_index(job, id);
    if (idx >= 0 && idx + 1 < (int)job.steps.size()) return job.steps[idx + 1].id;
    return "";
}

bool job_needs_exclusive(const Job& job, const OpRegistry& registry) {
    for (const auto& s : job.steps) {
        const OpHandler* h = registry.find(s.op);
        if (h && h->exclusive) return true;
    }
    return false;
}

// Newest first, because an old step may no longer describe a model once a newer one can't be
// resolved.
json models_to_restore(const Job& job) {
    json models = json::object();
    std::set<std::string> decided;
    SizeBudget references(kMaxReferencedBytes);
    for (auto s = job.steps.rbegin(); s != job.steps.rend(); ++s) {
        const bool load = s->op == "load";
        if (s->status != StepStatus::Completed || (!load && s->op != "unload")) continue;
        bool named = false;
        try {
            const SizeBudget before = references;
            json model;
            if (s->params.contains("model"))
                model = resolve_refs(s->params["model"], job.context, references);
            const std::string name = model.is_string() ? model.get<std::string>() : std::string();
            if (name.empty()) {
                if (load) continue;
                break;
            }
            const bool newest = decided.insert(name).second;
            named = true;
            if (!newest || !load) continue;
            references = before; // The params hold the name again, and it counts once.
            json params = resolve_refs(s->params, job.context, references);
            models[name] = std::move(params);
        } catch (const std::exception& e) {
            LOG(WARNING, "Jobs") << "job " << job.id << " restores no model from step '" << s->id
                                 << (named ? "': " : "' or before: ") << e.what() << std::endl;
            if (!named) break;
        }
    }
    return models;
}

}

JobManager::JobManager(std::string cache_dir, std::string config_dir, OpRegistry registry,
                       size_t max_kept_bytes)
    : storage_path_((fs::path(config_dir) /
                     "jobs.json").string()),
      registry_(std::move(registry)),
      max_kept_bytes_(max_kept_bytes) {
    load_from_disk();
    worker_ = std::thread(&JobManager::worker_main, this);
}

JobManager::~JobManager() {
    shutdown();
}

void JobManager::shutdown() {
    std::lock_guard<std::mutex> shutdown_lock(shutdown_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        // Jobs still queued stay queued on disk, and the next start recovers them.
        queue_.clear();
        for (auto& kv : controls_) {
            kv.second->interrupt_requested.store(true);
            kv.second->cancel.store(true);
        }
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void JobManager::load_from_disk() {
    json doc;
    {
        std::ifstream in(lemon::utils::path_from_utf8(storage_path_));
        if (!in) return;
        try {
            doc = json::parse(in);
        } catch (const std::exception& e) {
            LOG(WARNING, "Jobs") << "Could not load " << storage_path_ << ": " << e.what()
                                 << std::endl;
            return;
        }
    }
    try {
        int loaded = 0, recovered = 0, dropped = 0;
        for (const auto& jj : doc.value("jobs", json::array())) {
            Job job = Job::from_json(jj);
            if (job.id.empty()) continue;
            if (job.deleted) {
                dropped++;
                LOG(INFO, "Jobs") << "dropping tombstoned job " << job.id << std::endl;
                continue;
            }
            if (job.status == JobStatus::Running || job.status == JobStatus::Queued) {
                job.status = JobStatus::Interrupted;
                job.stopped_at = iso_now();
                job.error = "server restarted while the job was active";
                if (StepRecord* s = find_step(job, job.cursor))
                    if (s->status == StepStatus::Running) s->status = StepStatus::Pending;
                recovered++;
                LOG(WARNING, "Jobs") << "recovered active job " << job.id
                                     << " as interrupted (resumable at step '" << job.cursor
                                     << "')" << std::endl;
            }
            job.error = kept_error(std::move(job.error));
            for (auto& s : job.steps) s.error = kept_error(std::move(s.error));
            job.kept_bytes = count_kept(job);
            const std::string id = job.id;
            const size_t dash = id.rfind('-');
            if (dash != std::string::npos && dash + 1 < id.size()) {
                char* end = nullptr;
                const unsigned long long suffix = std::strtoull(id.c_str() + dash + 1, &end, 10);
                if (end && *end == '\0' && suffix > id_counter_) id_counter_ = suffix;
            }
            controls_[id] = std::make_shared<Control>();
            order_.push_back(id);
            jobs_.emplace(id, std::move(job));
            loaded++;
        }
        if (loaded)
            LOG(INFO, "Jobs") << "loaded " << loaded << " job(s) from " << storage_path_ << " ("
                              << recovered << " recovered as interrupted)" << std::endl;
        std::lock_guard<std::mutex> lock(mutex_);
        evict_above_limit_locked();
        if (dropped || (int)jobs_.size() < loaded) persist_locked();
    } catch (const std::exception& e) {
        LOG(WARNING, "Jobs") << "Could not restore jobs from " << storage_path_ << ": "
                             << e.what() << std::endl;
    }
}

void JobManager::persist_locked() {
    const std::string tmp = storage_path_ + ".tmp";
    bool write_ok = false;
    {
        std::ofstream out(lemon::utils::path_from_utf8(tmp), std::ios::trunc);
        out << R"({"version":1,"jobs":[)";
        const char* separator = "";
        for (const auto& id : order_) {
            auto it = jobs_.find(id);
            if (it == jobs_.end()) continue;
            out << separator << it->second.to_json();
            separator = ",";
        }
        out << "]}";
        out.flush();
        write_ok = out.good();
    }
    if (!write_ok) {
        LOG(WARNING, "Jobs") << "Could not write jobs to " << tmp
                             << " (keeping previous state on disk)" << std::endl;
        std::error_code rm;
        fs::remove(lemon::utils::path_from_utf8(tmp), rm);
        return;
    }
    std::error_code ec;
    lemon::utils::atomic_replace_file(lemon::utils::path_from_utf8(tmp),
                                      lemon::utils::path_from_utf8(storage_path_), ec);
    if (ec) LOG(WARNING, "Jobs") << "Could not persist jobs: " << ec.message() << std::endl;
}

void JobManager::enqueue_locked(const std::string& id) {
    queue_.push_back(id);
}

std::shared_ptr<JobManager::Control> JobManager::control_for_locked(const std::string& id) {
    auto it = controls_.find(id);
    if (it != controls_.end()) return it->second;
    auto ctrl = std::make_shared<Control>();
    controls_[id] = ctrl;
    return ctrl;
}

std::string JobManager::create(const std::string& name, std::vector<StepRecord> steps,
                               json inputs) {
    const std::string err = validate_steps(steps, registry_.names());
    if (!err.empty()) throw JobError(400, err);
    // A step copied from another job's record starts like any other.
    for (auto& s : steps) {
        s.status = StepStatus::Pending;
        s.failure_handled = false;
        s.duration_ms = 0;
        s.error.clear();
        s.output = json::object();
    }

    Job job;
    job.name = name;
    job.inputs = inputs.is_null() ? json::object() : std::move(inputs);
    job.steps = std::move(steps);
    job.kept_bytes = count_kept(job) + counted("inputs") + counted(job.inputs);
    if (job.kept_bytes > kMaxJobKeptBytes)
        throw JobError(400, kept_limit_error("the job", kMaxJobKeptBytes));
    job.context = {{"inputs", job.inputs}};

    std::lock_guard<std::mutex> lock(mutex_);
    // The worker is gone or going, so a job created now would only run after a restart.
    if (stop_) throw JobError(503, "the server is shutting down");

    size_t live = 0;
    bool evictable = false;
    for (const auto& existing : order_) {
        auto jit = jobs_.find(existing);
        if (jit == jobs_.end() || jit->second.deleted) continue;
        live++;
        if (is_terminal(jit->second.status)) evictable = true;
    }
    if (live >= kMaxJobs && !evictable)
        throw JobError(429, "job limit (" + std::to_string(kMaxJobs)
                            + ") reached and every existing job is still active or resumable; "
                              "delete a job first");

    if (unfinished_kept_locked("") + job.kept_bytes > max_kept_bytes_)
        throw JobError(429, kept_limit_error("all unfinished jobs together", max_kept_bytes_));

    char stamp[24];
    const std::time_t t = std::time(nullptr);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &t);
#else
    gmtime_r(&t, &tm_utc);
#endif
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm_utc);
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "%06llu", (unsigned long long)(++id_counter_));
    job.id = std::string("job-") + stamp + "-" + suffix;
    job.status = JobStatus::Queued;
    job.cursor = job.steps.front().id;
    job.created_at = iso_now();

    const std::string id = job.id;
    const size_t n_steps = job.steps.size();
    order_.insert(order_.begin(), id);
    controls_[id] = std::make_shared<Control>();
    jobs_.emplace(id, std::move(job));

    while (order_.size() > kMaxJobs && evict_oldest_finished_locked(0)) {}
    evict_above_limit_locked();

    enqueue_locked(id);
    persist_locked();
    cv_.notify_all();
    LOG(INFO, "Jobs") << "created job " << id << " '" << name << "' (" << n_steps << " steps)"
                      << std::endl;
    return id;
}

bool JobManager::evict_oldest_finished_locked(size_t bytes) {
    for (auto rit = order_.rbegin(); rit != order_.rend(); ++rit) {
        auto jit = jobs_.find(*rit);
        if (jit != jobs_.end() && is_terminal(jit->second.status) && jit->second.kept_bytes > bytes) {
            const std::string victim = *rit;
            jobs_.erase(victim);
            controls_.erase(victim);
            order_.erase(std::next(rit).base());
            return true;
        }
    }
    return false;
}

size_t JobManager::unfinished_kept_locked(const std::string& id) const {
    size_t bytes = 0;
    for (const auto& kv : jobs_)
        if (kv.first != id && !is_terminal(kv.second.status)) bytes += kv.second.kept_bytes;
    return bytes;
}

// Jobs that keep little make no room, so they go last.
void JobManager::evict_above_limit_locked() {
    size_t total;
    do {
        total = 0;
        for (const auto& kv : jobs_) total += kv.second.kept_bytes;
    } while (total > max_kept_bytes_
             && (evict_oldest_finished_locked(max_kept_bytes_ / kMaxJobs) || evict_oldest_finished_locked(0)));
}

json JobManager::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    json out = json::array();
    for (const auto& id : order_) {
        auto it = jobs_.find(id);
        if (it != jobs_.end() && !it->second.deleted) out.push_back(it->second.to_summary_json());
    }
    return out;
}

std::optional<Job> JobManager::get(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second.deleted) return std::nullopt;
    return it->second;
}

bool JobManager::pause(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second.deleted) return false;
    if (it->second.status == JobStatus::Queued) {
        queue_.erase(std::remove(queue_.begin(), queue_.end(), id), queue_.end());
        it->second.status = JobStatus::Paused;
        it->second.stopped_at = iso_now();
        persist_locked();
        LOG(INFO, "Jobs") << "paused queued job " << id << std::endl;
        return true;
    }
    if (it->second.status != JobStatus::Running) return false;
    control_for_locked(id)->pause_requested.store(true);
    LOG(INFO, "Jobs") << "pause requested for job " << id << " (takes effect at next step)"
                      << std::endl;
    return true;
}

bool JobManager::interrupt(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second.deleted) return false;
    if (it->second.status == JobStatus::Queued) {
        queue_.erase(std::remove(queue_.begin(), queue_.end(), id), queue_.end());
        it->second.status = JobStatus::Interrupted;
        it->second.stopped_at = iso_now();
        persist_locked();
        LOG(INFO, "Jobs") << "interrupted queued job " << id << std::endl;
        return true;
    }
    if (it->second.status != JobStatus::Running) return false;
    auto ctrl = control_for_locked(id);
    ctrl->interrupt_requested.store(true);
    ctrl->cancel.store(true);
    LOG(INFO, "Jobs") << "interrupt requested for job " << id << std::endl;
    return true;
}

bool JobManager::resume(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Resuming would clear the flags shutdown() set and hand the worker more to run.
    if (stop_) throw JobError(503, "the server is shutting down");
    auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second.deleted) return false;
    if (it->second.status != JobStatus::Paused && it->second.status != JobStatus::Interrupted)
        return false;
    auto ctrl = control_for_locked(id);
    ctrl->pause_requested.store(false);
    ctrl->interrupt_requested.store(false);
    ctrl->cancel.store(false);
    it->second.status = JobStatus::Queued;
    it->second.error.clear();
    it->second.stopped_at.clear();
    enqueue_locked(id);
    persist_locked();
    cv_.notify_all();
    LOG(INFO, "Jobs") << "resumed job " << id << " at step '" << it->second.cursor << "'"
                      << std::endl;
    return true;
}

bool JobManager::remove(const std::string& id, bool& active_out) {
    std::lock_guard<std::mutex> lock(mutex_);
    active_out = false;
    auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second.deleted) return false;
    if (id == active_id_) {
        active_out = true;
        it->second.deleted = true;
        persist_locked();
        auto ctrl = control_for_locked(id);
        ctrl->interrupt_requested.store(true);
        ctrl->cancel.store(true);
        ctrl->delete_requested.store(true);
        LOG(INFO, "Jobs") << "delete requested for active job " << id
                          << " (tombstoned; erased after cleanup)" << std::endl;
        return true;
    }
    if (it->second.status == JobStatus::Paused || it->second.status == JobStatus::Interrupted) {
        Job& job = it->second;
        job.deleted = true;
        // The cleanup needs only the id.
        job.name = job.cursor = "";
        job.inputs = job.context = json::object();
        job.steps.clear();
        job.kept_bytes = 0;
        control_for_locked(id)->delete_requested.store(true);
        persist_locked();
        enqueue_locked(id);
        cv_.notify_all();
        LOG(INFO, "Jobs") << "delete requested for " << to_string(it->second.status)
                          << " job " << id << " (tombstoned; erased after reconcile)"
                          << std::endl;
        return true;
    }
    jobs_.erase(id);
    controls_.erase(id);
    order_.erase(std::remove(order_.begin(), order_.end(), id), order_.end());
    queue_.erase(std::remove(queue_.begin(), queue_.end(), id), queue_.end());
    persist_locked();
    LOG(INFO, "Jobs") << "deleted job " << id << std::endl;
    return true;
}

void JobManager::worker_main() {
    while (true) {
        std::string id;
        std::shared_ptr<Control> ctrl;
        bool exclusive = false;
        bool cleanup_only = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (stop_ && queue_.empty()) return;
            if (queue_.empty()) continue;
            id = queue_.front();
            queue_.pop_front();
            auto it = jobs_.find(id);
            if (it == jobs_.end()) continue;
            ctrl = control_for_locked(id);
            if (it->second.deleted) {
                cleanup_only = true;
            } else if (it->second.status != JobStatus::Queued) {
                continue;
            } else {
                it->second.status = JobStatus::Running;
                if (it->second.started_at.empty()) it->second.started_at = iso_now();
                active_id_ = id;
                exclusive = job_needs_exclusive(it->second, registry_);
                persist_locked();
                LOG(INFO, "Jobs") << "running job " << id << " from step '" << it->second.cursor
                                  << "'" << std::endl;
            }
        }

        if (cleanup_only) {
            if (registry_.reconcile_unload) registry_.reconcile_unload(id);
            if (registry_.discard_exclusive) registry_.discard_exclusive(id);
            std::lock_guard<std::mutex> lock(mutex_);
            jobs_.erase(id);
            controls_.erase(id);
            order_.erase(std::remove(order_.begin(), order_.end(), id), order_.end());
            queue_.erase(std::remove(queue_.begin(), queue_.end(), id), queue_.end());
            persist_locked();
            LOG(INFO, "Jobs") << "erased deleted job " << id << " after reconcile" << std::endl;
            continue;
        }

        struct ExclusiveGuard {
            const OpRegistry& reg;
            const std::string& id;
            bool held = false;
            bool begin(CancelFlag* cancel) {
                if (reg.begin_exclusive && !reg.begin_exclusive(id, cancel)) return false;
                held = true;
                LOG(INFO, "Jobs") << "job " << id << " acquired exclusive slot" << std::endl;
                return true;
            }
            ~ExclusiveGuard() {
                if (held && reg.end_exclusive) reg.end_exclusive();
                if (held) LOG(INFO, "Jobs") << "job " << id << " released exclusive slot" << std::endl;
            }
        } guard{registry_, id};

        bool ready = !exclusive || guard.begin(&ctrl->cancel);
        if (ready && guard.held && registry_.restore_exclusive) {
            json manifest = json::object();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = jobs_.find(id);
                if (it != jobs_.end()) manifest = models_to_restore(it->second);
            }
            ready = registry_.restore_exclusive(id, manifest, &ctrl->cancel);
        }
        if (ready) {
            execute(id, ctrl);
        } else {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = jobs_.find(id);
            if (it != jobs_.end()) {
                it->second.status = JobStatus::Interrupted;
                it->second.stopped_at = iso_now();
                if (stop_) it->second.error = kStoppedError;
                persist_locked();
            }
            LOG(INFO, "Jobs") << "job " << id
                              << " interrupted while waiting for the exclusive slot" << std::endl;
        }
        bool interrupted = false;
        bool over = true; // A finished job may already be evicted.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = jobs_.find(id);
            if (it != jobs_.end()) {
                interrupted = it->second.status == JobStatus::Interrupted;
                over = is_terminal(it->second.status);
            }
            active_id_.clear();
        }

        if (interrupted && registry_.reconcile_unload) {
            registry_.reconcile_unload(id);
            LOG(INFO, "Jobs") << "job " << id << " interrupted — reconciled job-loaded model(s)"
                              << std::endl;
        }
        if (over && registry_.discard_exclusive) registry_.discard_exclusive(id);

        if (ctrl->delete_requested.load()) {
            if (registry_.discard_exclusive) registry_.discard_exclusive(id);
            std::lock_guard<std::mutex> lock(mutex_);
            jobs_.erase(id);
            controls_.erase(id);
            order_.erase(std::remove(order_.begin(), order_.end(), id), order_.end());
            queue_.erase(std::remove(queue_.begin(), queue_.end(), id), queue_.end());
            persist_locked();
            LOG(INFO, "Jobs") << "erased deleted job " << id << " after cleanup" << std::endl;
        }
    }
}

void JobManager::execute(const std::string& id, const std::shared_ptr<Control>& ctrl) {
    using clock = std::chrono::steady_clock;

    while (true) {
        json params;
        json context_snapshot;
        json extracts;
        std::string op;
        const OpHandler* handler = nullptr;
        std::string step_id;
        SizeBudget references(kMaxReferencedBytes);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = jobs_.find(id);
            if (it == jobs_.end()) return;
            Job& job = it->second;

            if (ctrl->interrupt_requested.load()) {
                if (StepRecord* s = find_step(job, job.cursor)) s->status = StepStatus::Pending;
                job.status = JobStatus::Interrupted;
                job.stopped_at = iso_now();
                if (stop_) job.error = kStoppedError;
                persist_locked();
                LOG(INFO, "Jobs") << "job " << id << " interrupted at step '" << job.cursor << "'"
                                  << std::endl;
                return;
            }
            if (ctrl->pause_requested.load()) {
                job.status = JobStatus::Paused;
                job.stopped_at = iso_now();
                persist_locked();
                LOG(INFO, "Jobs") << "job " << id << " paused before step '" << job.cursor << "'"
                                  << std::endl;
                return;
            }
            if (job.cursor.empty()) {
                job.status = JobStatus::Completed;
                for (auto& st : job.steps)
                    if (st.status == StepStatus::Pending) st.status = StepStatus::Skipped;
                if (job.finished_at.empty()) job.finished_at = iso_now();
                persist_locked();
                LOG(INFO, "Jobs") << "job " << id << " completed" << std::endl;
                return;
            }

            StepRecord* s = find_step(job, job.cursor);
            if (!s) {
                job.status = JobStatus::Failed;
                job.error = kept_error("cursor points to unknown step '" + job.cursor + "'");
                job.finished_at = iso_now();
                persist_locked();
                return;
            }

            bool skip = false;
            try {
                skip = !eval_condition(s->when, job.context, references);
            } catch (const std::exception& e) {
                s->status = StepStatus::Failed;
                s->error = kept_error(e.what());
                job.status = JobStatus::Failed;
                job.error = s->error;
                job.finished_at = iso_now();
                persist_locked();
                return;
            }
            if (skip) {
                s->status = StepStatus::Skipped;
                LOG(DEBUG, "Jobs") << "job " << id << " step '" << s->id
                                   << "' skipped (when=false)" << std::endl;
                job.cursor = next_in_list(job, s->id);
                persist_locked();
                continue;
            }

            handler = registry_.find(s->op);
            if (!handler) {
                s->status = StepStatus::Failed;
                s->error = kept_error("unknown op '" + s->op + "'");
                job.status = JobStatus::Failed;
                job.error = s->error;
                job.finished_at = iso_now();
                persist_locked();
                return;
            }

            try {
                params = resolve_refs(s->params, job.context, references);
            } catch (const std::exception& e) {
                s->status = StepStatus::Failed;
                s->error = kept_error(e.what());
                job.status = JobStatus::Failed;
                job.error = s->error;
                job.finished_at = iso_now();
                persist_locked();
                return;
            }

            s->status = StepStatus::Running;
            step_id = s->id;
            extracts = s->extract;
            op = s->op;
            context_snapshot = job.context;
            context_snapshot[kJobIdContextKey] = id;
            ctrl->cancel.store(false);
            persist_locked();
            LOG(DEBUG, "Jobs") << "job " << id << " running step '" << s->id << "' (op " << s->op
                               << ")" << std::endl;
        }

        json output;
        std::string run_error;
        bool ok = true;
        const auto t0 = clock::now();
        try {
            output = handler->run(params, context_snapshot, ctrl->cancel);
        } catch (const std::exception& e) {
            ok = false;
            run_error = kept_error(e.what());
        }
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();

        std::vector<std::pair<std::string, const json*>> found{{step_id, &output}};
        std::vector<std::pair<std::string, json>> added;
        std::exception_ptr extract_error;
        std::optional<MediaStoreBudget> budget;
        size_t kept_bytes = 0;
        if (ok) {
            try {
                for (auto extract = extracts.begin(); extract != extracts.end(); ++extract) {
                    const json& value = expr_detail::resolve_ref_path(
                        extract.value().get<std::string>(), output);
                    if (extract.key() == step_id) found[0].second = &value;
                    else found.emplace_back(extract.key(), &value);
                }
            } catch (const std::exception&) {
                extract_error = std::current_exception();
            }
            // New jobs leave this much free, so they can't make a running job fail.
            const size_t all = max_kept_bytes_ + kMaxJobKeptBytes;
            size_t limit = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = jobs_.find(id);
                if (it == jobs_.end()) return;
                const Job& job = it->second;
                budget.emplace(job, output, step_id);
                limit = std::min(kMaxJobKeptBytes, all - std::min(all, unfinished_kept_locked(id)));
                kept_bytes = job.kept_bytes;
                for (const auto& [key, value] : found) {
                    const auto old = job.context.find(key);
                    if (old != job.context.end()) kept_bytes -= counted(key) + counted(*old);
                }
            }
            SizeBudget kept(limit - std::min(limit, kept_bytes));
            bool fits = output.empty() || kept.take(output);
            const bool media = media_result_bytes(output) != 0;
            for (const auto& [key, value] : found) {
                if (value != &output) budget->resolve_extract(key, *value, media);
                fits = fits && kept.take(key) && kept.take(*value);
            }
            kept_bytes = limit - kept.left();
            if (budget->bytes > kMaxJobMediaStoreBytes) {
                ok = false;
                run_error = op + " output would exceed the per-job media store limit of " +
                            std::to_string(kMaxJobMediaStoreBytes) + " bytes";
            } else if (!fits) {
                ok = false;
                run_error = limit < kMaxJobKeptBytes ? kept_limit_error("all unfinished jobs together", all)
                                                     : kept_limit_error("the job", kMaxJobKeptBytes);
            } else {
                for (const auto& [key, value] : found) added.emplace_back(key, *value);
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = jobs_.find(id);
            if (it == jobs_.end()) return;
            Job& job = it->second;
            StepRecord* s = find_step(job, step_id);
            if (!s) return;
            s->duration_ms = ms;

            if (ctrl->interrupt_requested.load()) {
                s->status = StepStatus::Pending;
                s->error.clear();
                job.status = JobStatus::Interrupted;
                job.stopped_at = iso_now();
                if (stop_) job.error = kStoppedError;
                persist_locked();
                LOG(INFO, "Jobs") << "job " << id << " interrupted during step '" << step_id << "'"
                                  << std::endl;
                return;
            }

            if (ok) {
                s->output = std::move(output);
                for (auto& [key, value] : added) job.context[key] = std::move(value);
                job.kept_bytes = kept_bytes;
                evict_above_limit_locked();
                try {
                    if (extract_error) std::rethrow_exception(extract_error);
                    job.media_extract_bytes = std::move(budget->extracts);
                    const std::string next = next_after_success(job, *s, references);
                    s->status = StepStatus::Completed;
                    job.cursor = next;
                    LOG(DEBUG, "Jobs") << "job " << id << " step '" << step_id << "' completed in "
                                       << ms << "ms -> "
                                       << (next.empty() ? "end" : "'" + next + "'") << std::endl;
                } catch (const std::exception& e) {
                    s->status = StepStatus::Failed;
                    s->error = kept_error(e.what());
                    job.status = JobStatus::Failed;
                    job.error = s->error;
                    job.finished_at = iso_now();
                    persist_locked();
                    LOG(ERROR, "Jobs") << "job " << id << " failed at step '" << step_id
                                       << "' (extract/branch): " << s->error << std::endl;
                    return;
                }
            } else {
                s->status = StepStatus::Failed;
                s->error = run_error;
                if (s->on_fail == kOnFailAbort) {
                    job.status = JobStatus::Failed;
                    job.error = run_error;
                    job.finished_at = iso_now();
                    persist_locked();
                    LOG(ERROR, "Jobs") << "job " << id << " failed at step '" << step_id << "' (op "
                                       << s->op << "): " << run_error << std::endl;
                    return;
                } else if (s->on_fail == kOnFailContinue) {
                    s->failure_handled = true;
                    job.cursor = next_in_list(job, s->id);
                    LOG(WARNING, "Jobs") << "job " << id << " step '" << step_id
                                         << "' failed (" << run_error << "), continuing" << std::endl;
                } else {
                    s->failure_handled = true;
                    job.cursor = s->on_fail;
                    LOG(WARNING, "Jobs") << "job " << id << " step '" << step_id << "' failed ("
                                         << run_error << "), branching to '" << s->on_fail << "'"
                                         << std::endl;
                }
            }
            persist_locked();
        }
    }
}

}
}
