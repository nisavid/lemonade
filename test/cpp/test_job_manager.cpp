#include "lemon/jobs/job_manager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifdef __GLIBC__
#include <malloc.h>
#endif

using namespace lemon::jobs;
namespace fs = std::filesystem;

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

static json numbers(size_t count) {
    return json(json::array_t(count, 1));
}

static json chat_answer(int tokens, int top) {
    const json token = {{"id", 12345},
                        {"token", " word"},
                        {"bytes", {32, 119, 111, 114, 100}},
                        {"logprob", -0.123456}};
    json entry = token;
    entry["top_logprobs"] = json(std::vector<json>(top, token));
    const json content(std::vector<json>(tokens, entry));
    return {{"choices", json::array({{{"index", 0},
                                      {"message", {{"role", "assistant"}, {"content", "hello"}}},
                                      {"logprobs", {{"content", content}}}}})}};
}

static std::atomic<int> g_waiting{0};
static std::atomic<bool> g_go{false};
static std::atomic<int> g_discarded{0};

static OpRegistry registry(json* manifest = nullptr) {
    OpRegistry out;
    const auto add = [&](const std::string& name, auto run, bool exclusive = false) {
        out.register_op(name, {run, exclusive});
    };
    add("numbers", [](const json& params, const json&, CancelFlag&) -> json {
        return {{"value", numbers(params["count"].get<size_t>())}};
    });
    add("numbers later", [](const json& params, const json&, CancelFlag& cancel) -> json {
        ++g_waiting;
        while (!g_go.load() && !cancel.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return {{"value", numbers(params["count"].get<size_t>())}};
    });
    add("chat", [](const json& params, const json&, CancelFlag&) -> json {
        return chat_answer(params["tokens"].get<int>(), params["top"].get<int>());
    });
    add("echo", [](const json& params, const json&, CancelFlag&) -> json { return params; });
    add("fail", [](const json& params, const json&, CancelFlag&) -> json {
        // Saving a job fails when its params hold invalid UTF-8, so the step makes it.
        std::string text = params["text"].get<std::string>();
        std::replace(text.begin(), text.end(), '?', '\xFF');
        throw std::runtime_error(text);
    });
    add("wait", [](const json&, const json&, CancelFlag& cancel) -> json {
        ++g_waiting;
        while (!cancel.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return json::object();
    });
    for (const char* op : {"load", "unload"})
        add(op, [](const json&, const json&, CancelFlag&) -> json { return json::object(); }, true);
    out.restore_exclusive = [manifest](const std::string&, const json& models, CancelFlag*) {
        if (manifest) *manifest = models;
        return true;
    };
    out.discard_exclusive = [](const std::string&) { ++g_discarded; };
    return out;
}

struct Jobs {
    explicit Jobs(size_t max_kept = JobManager::kMaxKeptBytes, json* manifest = nullptr)
        : folder(fs::temp_directory_path()
                 / ("lemonade-jobs-" + std::to_string(
                        std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(folder);
        load(max_kept, manifest);
    }
    void load(size_t max_kept = JobManager::kMaxKeptBytes, json* manifest = nullptr) {
        manager.reset();
        manager = std::make_unique<JobManager>(folder.string(), folder.string(), registry(manifest),
                                               max_kept);
    }
    ~Jobs() {
        manager.reset();
        std::error_code ec;
        fs::remove_all(folder, ec);
#ifdef __GLIBC__
        malloc_trim(0); // Keeps the peak of all tests at that of the largest one
#endif
    }

    std::string start(const json& steps, json inputs = json::object()) {
        std::vector<StepRecord> records;
        for (const auto& step : steps) records.push_back(StepRecord::from_json(step));
        return manager->create("job", std::move(records), std::move(inputs));
    }
    json wait_for(const std::string& id, JobStatus status) {
        json job = {{"id", id}, {"status", ""}, {"error", ""}};
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (std::chrono::steady_clock::now() < end) {
            for (const auto& listed : manager->list())
                if (listed["id"] == id) job = listed;
            if (job["status"] == to_string(status) || job["status"] == "completed"
                || job["status"] == "failed")
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (job["status"] != to_string(status))
            check("the job reaches the status " + to_string(status), false);
        return job;
    }
    json run(const json& steps, JobStatus status, json inputs = json::object()) {
        return wait_for(start(steps, std::move(inputs)), status);
    }

    void wait_until_waiting() {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (g_waiting.exchange(0) == 0) {
            if (std::chrono::steady_clock::now() > end) return check("a step waits", false);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    void interrupt_waiting(const std::string& id) {
        wait_until_waiting();
        manager->interrupt(id);
        wait_for(id, JobStatus::Interrupted);
    }

    fs::path folder;
    std::unique_ptr<JobManager> manager;
};

static json numbers_step(const std::string& id, size_t count, const json& extract = json::object()) {
    return {{"id", id}, {"op", "numbers"}, {"params", {{"count", count}}}, {"extract", extract}};
}

static const std::string kJobLimit = "the job must not keep more than 256 MiB of inputs, steps, outputs, and "
                                     "extracts";

static void test_kept_by_a_job() {
    const size_t bytes_per_number = 64;
    // An output counts twice because the context holds a copy.
    const size_t count = 60 * 1024 * 1024 / bytes_per_number;
    Jobs().run({numbers_step("a", count), numbers_step("b", count)}, JobStatus::Completed);
    const json failed = Jobs().run({numbers_step("a", count), numbers_step("b", count),
                                 numbers_step("c", count)}, JobStatus::Failed);
    check("kept: outputs alone reach the limit", failed.value("error", "") == kJobLimit);

    json steps = json::array();
    for (const char* id : {"a", "b", "c", "d"})
        steps.push_back(numbers_step(id, 27 * 1024 * 1024 / bytes_per_number, {{"last", "value"}}));
    Jobs().run(steps, JobStatus::Completed);
    for (size_t i = 0; i < steps.size(); ++i) steps[i]["extract"] = {{"last" + std::to_string(i), "value"}};
    check("kept: only the last value of a key counts",
          Jobs().run(steps, JobStatus::Failed).value("error", "") == kJobLimit);
}

static void test_chat_answers_with_logprobs() {
    struct Case { int steps, tokens, top; };
    for (const Case& c : {Case{1, 2000, 20}, Case{4, 2048, 5}, Case{10, 256, 20}}) {
        Jobs jobs;
        json steps = json::array();
        for (int i = 0; i < c.steps; ++i)
            steps.push_back({{"id", "s" + std::to_string(i)}, {"op", "chat"},
                             {"params", {{"tokens", c.tokens}, {"top", c.top}}}});
        steps.push_back({{"id", "end"}, {"op", "echo"},
                         {"params", {{"text", "${s0.choices.0.message.content}"}}}});
        const json job = jobs.run(steps, JobStatus::Completed);
        check("kept: " + std::to_string(c.steps) + " chat answers with logprobs",
              jobs.manager->get(job["id"])->steps.back().output == json{{"text", "hello"}});
    }
}

static std::string refusal(Jobs& jobs, const json& steps, json inputs = json::object(), std::string* id = nullptr) {
    try {
        const std::string started = jobs.start(steps, std::move(inputs));
        if (id) *id = started;
        return "";
    } catch (const JobError& e) {
        return std::to_string(e.status) + " " + e.what();
    }
}

static const json kEcho = json::array({{{"id", "a"}, {"op", "echo"}}});
static const std::string kSmallLimit = "429 all unfinished jobs together must not keep more than 4 MiB of "
                                       "inputs, steps, outputs, and extracts";

static void test_failed_extracts() {
    const auto counts_the_same = [](Jobs& jobs, const std::string& id) {
        const size_t kept = jobs.manager->get(id)->kept_bytes;
        jobs.load();
        return kept <= 256 * 1024 * 1024 && jobs.manager->get(id)->kept_bytes == kept;
    };
    Jobs jobs;
    const std::string id = jobs.run({numbers_step("a", 100, {{"k", "value"}}),
                                     numbers_step("b", 200, {{"e", "value"}, {"k", "missing"}, {"l", "value"}})},
                                    JobStatus::Failed)["id"];
    const json context = jobs.manager->get(id)->context;
    check("extract: the earlier values stay when one fails",
          context["k"] == numbers(100) && context["e"] == numbers(200) && !context.contains("l")
              && context["b"] == json{{"value", numbers(200)}});
    check("extract: a job with a failed extract counts the same", counts_the_same(jobs, id));

    const size_t count = 40 * 1024 * 1024 / 64;
    Jobs replaced;
    const json job = replaced.run(
        {numbers_step("a", count, {{"k", "value"}}),
         numbers_step("b", count, {{"e", "value"}, {"f", "value"}, {"k", "missing"}})}, JobStatus::Failed);
    check("extract: a value whose extract fails still counts",
          job.value("error", "") == kJobLimit && counts_the_same(replaced, job["id"]));
    Jobs own;
    const json named = own.run(json::array({numbers_step("a", count * 9 / 4, {{"e", "value"}, {"a", "missing"}})}),
                               JobStatus::Failed);
    check("extract: an output whose own extract fails still counts",
          named.value("error", "") == kJobLimit && counts_the_same(own, named["id"]));
}

static void test_kept_by_all_jobs() {
    Jobs jobs(4 * 1024 * 1024);
    const auto kept = [&](const std::string& id) { return jobs.manager->get(id).has_value(); };
    const json steps = json::array({numbers_step("a", 8 * 1024)});
    const std::string small = jobs.run(kEcho, JobStatus::Completed)["id"];
    const std::string first = jobs.run(steps, JobStatus::Completed)["id"];
    const std::string second = jobs.run(steps, JobStatus::Completed)["id"];
    const std::string third = jobs.run(steps, JobStatus::Completed)["id"];
    check("evict: jobs within the limit stay", kept(small) && kept(first) && kept(second));
    const std::string fourth = jobs.run(steps, JobStatus::Completed)["id"];
    check("evict: the oldest finished job goes first", !kept(first) && kept(second) && kept(third) && kept(fourth));
    for (int i = 0; i < 4; ++i) jobs.run(steps, JobStatus::Completed);
    check("evict: a job that keeps little stays", kept(small) && !kept(fourth));
    jobs.load(1024 * 1024);
    check("evict: loaded jobs keep the limit", kept(small) && jobs.manager->list().size() == 1);
    jobs.load(4 * 1024 * 1024);
    check("evict: a job evicted at startup doesn't come back", jobs.manager->list().size() == 1);
    jobs.load(1024 * 1024);

    const std::string waiting = jobs.start(json::array({{{"id", "a"}, {"op", "wait"}}}),
                                           {{"x", numbers((1024 - 20) * 1024 / 128)}});
    jobs.interrupt_waiting(waiting);
    const std::string newer = jobs.run(json::array({numbers_step("a", 100)}), JobStatus::Completed)["id"];
    check("evict: jobs that keep little go when no other is left", !kept(small) && kept(newer) && kept(waiting));
}

static void test_job_evicted_at_once() {
    Jobs jobs(1024 * 1024);
    g_discarded = 0;
    // The worker takes a while to free its copy of the answer, so the next job evicts this one first.
    const std::string id = jobs.run(
        {{{"id", "a"}, {"op", "chat"}, {"params", {{"tokens", 6000}, {"top", 20}}}},
         {{"id", "b"}, {"op", "fail"}, {"params", {{"text", "stop"}}}}}, JobStatus::Failed)["id"];
    const std::string next = jobs.start(json::array({{{"id", "a"}, {"op", "wait"}}}));
    const bool evicted = !jobs.manager->get(id);
    jobs.wait_until_waiting();
    check("evict: the state of a job evicted at once is discarded", evicted && g_discarded == 1);
    jobs.manager->interrupt(next);
    jobs.wait_for(next, JobStatus::Interrupted);
}

static void test_unfinished_jobs() {
    Jobs jobs(4 * 1024 * 1024);
    g_go = false;
    const std::string unfinished = jobs.start(
        {{{"id", "a"}, {"op", "numbers later"}, {"params", {{"count", 100 * 1024 * 1024 / 64}}}},
         {{"id", "b"}, {"op", "wait"}}});
    jobs.wait_until_waiting();
    const std::string next = jobs.start(json::array({numbers_step("a", 40 * 1024 * 1024 / 64)}));
    g_go = true;
    jobs.interrupt_waiting(unfinished);
    const json failed = jobs.wait_for(next, JobStatus::Failed);
    check("kept: unfinished jobs count together",
          failed.value("error", "") == "all unfinished jobs together must not keep more than 260 MiB of inputs, steps, "
                             "outputs, and extracts");
    check("evict: an unfinished job stays", jobs.manager->get(unfinished).has_value());
}

static void test_new_jobs_leave_room() {
    Jobs jobs(4 * 1024 * 1024);
    g_go = false;
    const std::string running = jobs.start(
        json::array({{{"id", "a"}, {"op", "numbers later"}, {"params", {{"count", 64 * 1024}}}}}));
    jobs.wait_until_waiting();
    int accepted = 0;
    std::string id, refused;
    while (accepted < 10 && (refused = refusal(jobs, kEcho, {{"x", numbers(8 * 1024)}}, &id)).empty()) {
        jobs.manager->pause(id);
        ++accepted;
    }
    check("kept: new jobs up to the limit", accepted == 3 && refused == kSmallLimit);
    g_go = true;
    check("kept: a running job completes above it",
          jobs.wait_for(running, JobStatus::Completed)["status"] == "completed");
}

static void test_deleted_jobs() {
    Jobs jobs(4 * 1024 * 1024);
    const std::string running = jobs.start(json::array({{{"id", "a"}, {"op", "wait"}}}));
    jobs.wait_until_waiting();
    std::vector<std::string> paused;
    for (int i = 0; i < 4; ++i) {
        paused.push_back(jobs.start(kEcho, {{"x", numbers(7 * 1024)}}));
        jobs.manager->pause(paused.back());
    }
    check("delete: paused jobs count", refusal(jobs, kEcho, {{"x", numbers(7 * 1024)}}) == kSmallLimit);
    bool active = false;
    for (const auto& id : paused) jobs.manager->remove(id, active);
    check("delete: deleted jobs make room at once", refusal(jobs, kEcho, {{"x", numbers(7 * 1024)}}).empty());
    jobs.manager->interrupt(running);
    jobs.wait_for(running, JobStatus::Interrupted);
}

static void test_inputs() {
    const auto refused = [](Jobs& jobs, size_t count) {
        json inputs;
        inputs["x"] = numbers(count);
        return refusal(jobs, kEcho, std::move(inputs));
    };
    const size_t most = 128 * 1024 * 1024 / 64;
    check("inputs: 128 MiB pass", [&] { Jobs jobs; return refused(jobs, most / 2); }().empty());
    check("inputs: more than 256 MiB rejected",
          [&] { Jobs jobs; return refused(jobs, most); }() == "400 " + kJobLimit);

    Jobs jobs(4 * 1024 * 1024);
    const std::string finished = jobs.run(kEcho, JobStatus::Completed, {{"x", numbers(20 * 1024)}})["id"];
    check("inputs: a new job evicts finished jobs",
          refused(jobs, 20 * 1024).empty() && !jobs.manager->get(finished));
}

static void test_steps() {
    check("steps: params of many small values rejected", [] {
        Jobs jobs;
        json step = {{"id", "a"}, {"op", "load"}};
        step["params"]["x"] = numbers(256 * 1024 * 1024 / 64);
        return refusal(jobs, json::array({std::move(step)}));
    }() == "400 " + kJobLimit);

    const auto counts = [](const json& steps, int mib, const std::string& name = "") {
        const auto fits = [&](int limit) {
            Jobs jobs(limit * 1024 * 1024);
            std::vector<StepRecord> records;
            for (const auto& step : steps) records.push_back(StepRecord::from_json(step));
            try {
                jobs.manager->create(name, std::move(records), json::object());
                return true;
            } catch (const JobError& e) {
                return e.status != 429;
            }
        };
        return fits(mib) && !fits(mib - 1);
    };
    const std::string text(5 * 1024 * 1024 / 2, 'x');
    const std::string condition = "'" + text + "' == ''";
    const json parts = {{"params", {{"x", text}}},
                        {"extract", {{"x", text}}},
                        {"when", condition},
                        {"branch", json::array({{{"when", condition}, {"goto", "b"}}})}};
    for (auto part = parts.begin(); part != parts.end(); ++part) {
        json step = {{"id", "a"}, {"op", "load"}};
        step[part.key()] = part.value();
        check("steps: " + part.key() + " counts once", counts({step, {{"id", "b"}, {"op", "load"}}}, 3));
    }
    check("steps: the job's name counts", counts(kEcho, 3, text));
    check("steps: an id counts", counts(json::array({{{"id", text}, {"op", "load"}}}), 3));
    for (const char* target : {"on_done", "on_fail"}) {
        json step = {{"id", "a"}, {"op", "load"}};
        step[target] = text;
        check(std::string("steps: ") + target + " counts", counts({step, {{"id", text}, {"op", "load"}}}, 6));
    }
    json many = json::array();
    for (int i = 0; i < 600; ++i) many.push_back({{"id", std::to_string(i)}, {"op", "load"}});
    check("steps: each counts 4 KiB for its error", counts(many, 3));
}

static void test_loaded_job_counts_the_same() {
    json with_branch = numbers_step("a", 100, {{"last", "value"}});
    with_branch["when"] = "${inputs.x} == 1";
    with_branch["branch"] = json::array({{{"when", "true"}, {"goto", "w"}}});
    const json wait = {{"id", "w"}, {"op", "wait"}, {"params", {{"x", {1, "text"}}}}};
    const std::vector<std::pair<std::string, json>> cases = {
        {"no completed step", {wait, numbers_step("a", 100)}},
        {"a completed step", {with_branch, wait}},
        {"an empty output", {{{"id", "a"}, {"op", "echo"}}, wait}},
        {"an extract named like its step", {numbers_step("a", 100, {{"a", "value"}}), wait}},
        {"a failed step", {{{"id", "a"}, {"op", "fail"}, {"params", {{"text", "stop"}}}, {"on_fail", "continue"}}, wait}},
    };
    for (const auto& [name, steps] : cases) {
        Jobs jobs;
        const std::string id = jobs.start(steps, {{"x", 1}});
        jobs.interrupt_waiting(id);
        const size_t before = jobs.manager->get(id)->kept_bytes;
        jobs.load();
        check("load: a job with " + name + " counts the same",
              before > 0 && jobs.manager->get(id)->kept_bytes == before);
    }
}

static void test_error_text() {
    Jobs jobs;
    std::string text;
    for (int i = 0; i < 5000; ++i) text += "\xC3\xA9";
    const auto fail = [&](const std::string& with) {
        const json job = jobs.run(
            json::array({{{"id", "a"}, {"op", "fail"}, {"params", {{"text", with}}}}}),
            JobStatus::Failed);
        return *jobs.manager->get(job["id"]);
    };
    const Job job = fail(text);
    check("error: a long text is cut at a whole character",
          job.error == text.substr(0, 4092) + "..." && job.steps[0].error == job.error);
    const std::string fits(4096, 'x');
    check("error: a text of 4 KiB stays", fail(fits).error == fits);
    check("error: invalid UTF-8 is replaced", fail("a? b").error == "a\xEF\xBF\xBD b");
    check("error: a text of invalid UTF-8 is cut",
          fail(std::string(4096, '?')).error == [] {
              std::string replaced;
              for (int i = 0; i < 1364; ++i) replaced += "\xEF\xBF\xBD";
              return replaced + "...";
          }());

    const std::string old(5000, 'x');
    jobs.manager.reset();
    std::ofstream(jobs.folder / "jobs.json")
        << json{{"jobs", json::array({{{"id", "job-1"}, {"status", "interrupted"}, {"error", old}, {"cursor", old},
                                       {"steps", json::array({{{"id", "a"}, {"op", "echo"}, {"error", old}}})}}})}};
    jobs.load();
    const Job loaded = *jobs.manager->get("job-1");
    check("error: a loaded text is cut", loaded.error.size() == 4096 && loaded.steps[0].error.size() == 4096);
    jobs.manager->resume("job-1");
    jobs.wait_for("job-1", JobStatus::Failed);
    check("error: the text for an unknown cursor is cut", jobs.manager->get("job-1")->error.size() == 4096);
}

static void test_new_job_starts_pending() {
    json manifest;
    Jobs jobs(JobManager::kMaxKeptBytes, &manifest);
    const json done = {{"status", "completed"}, {"output", {{"x", 1}}}, {"error", "old"},
                       {"duration_ms", 5}, {"failure_handled", true}};
    json load = {{"id", "b"}, {"op", "load"}, {"params", {{"model", "m"}}}};
    load.update(done);
    const json job = jobs.run({{{"id", "a"}, {"op", "fail"}, {"params", {{"text", "stop"}}}}, load},
                              JobStatus::Failed);
    const StepRecord step = jobs.manager->get(job["id"])->steps[1];
    check("create: a step starts as pending", step.status == StepStatus::Pending);
    check("create: a step starts without a result",
          step.output.empty() && step.error.empty() && step.duration_ms == 0 && !step.failure_handled);
    check("create: no model is restored for a new job", manifest == json::object());
}

using Sizes = std::map<std::string, int>;

static Sizes restored(json steps) {
    steps.push_back({{"op", "wait"}});
    for (size_t i = 0; i < steps.size(); ++i) steps[i]["id"] = "s" + std::to_string(i);
    json manifest;
    Jobs jobs(JobManager::kMaxKeptBytes, &manifest);
    const std::string id = jobs.start(steps, {{"mib", numbers(1024 * 1024 / 64)}, {"name", "m"}});
    jobs.interrupt_waiting(id);
    jobs.manager->resume(id);
    jobs.interrupt_waiting(id);
    Sizes sizes;
    for (auto it = manifest.begin(); it != manifest.end(); ++it) sizes[it.key()] = it.value()["ctx_size"];
    return sizes;
}

static void test_restored_models() {
    const auto load = [](const std::string& model, const json& ctx_size, size_t mib = 0) -> json {
        return {{"op", "load"},
                {"params", {{"model", model}, {"ctx_size", ctx_size},
                            {"x", json::array_t(mib, "${inputs.mib}")}}}};
    };
    const auto unload = [](const json& params) -> json { return {{"op", "unload"}, {"params", params}}; };
    const json unload_m = unload({{"model", "m"}});

    check("resume: the last load or unload of a model counts",
          restored({load("n", 1), load("m", 1), unload_m, load("m", 2), unload({{"model", "n"}}), load("o", 3)})
              == Sizes{{"m", 2}, {"o", 3}});
    check("resume: the steps to restore share one limit",
          restored({load("m", 1, 40), load("n", 2, 40)}) == Sizes{{"n", 2}});
    json full = load("${inputs.name}", 1, 63);
    const size_t mib = 1024 * 1024, name = 65;
    for (size_t left = 64 * mib - 63 * (mib + 64) - name; left >= name; left -= name)
        full["params"]["x"].push_back("${inputs.name}");
    check("resume: a model whose settings just fit is restored", restored({full}) == Sizes{{"m", 1}});
    check("resume: a model gets its newest settings above the limit",
          restored({load("m", 1, 40), load("m", 2, 40)}) == Sizes{{"m", 2}});
    check("resume: a model whose newest settings exceed the limit isn't restored",
          restored({load("m", 1), load("m", 2, 40), load("n", 3, 40)}) == Sizes{{"n", 3}});
    check("resume: an unloaded model isn't restored above the limit",
          restored({load("m", 1, 40), load("n", 2, 40), unload_m}) == Sizes{{"n", 2}});
    for (const json& all : {json::object(), json{{"model", ""}}})
        check("resume: no model from before an unload of all is restored above the limit",
              restored({load("m", 1), load("n", 2, 40), unload(all), load("o", 3, 40)})
                  == Sizes{{"o", 3}});
    check("resume: no model from before an unknown one is restored",
          restored({load("m", 1), unload({{"model", "${inputs.name}"}}), load("n", 2, 40), load("o", 3, 40)})
              == Sizes{{"o", 3}});
    check("resume: settings that aren't used leave room for another model",
          restored({load("n", 1, 20), load("m", 2, 40), load("m", 3, 40)})
              == Sizes{{"m", 3}, {"n", 1}});

    const auto extract = [](const json& value) -> json {
        return {{"op", "echo"}, {"params", {{"value", value}}}, {"extract", {{"k", "value"}}}};
    };
    check("resume: a model whose newest settings are gone isn't restored",
          restored({extract({{"size", 2}}), load("m", 1), load("m", "${k.size}"), extract(3), load("n", 4)})
              == Sizes{{"n", 4}});
}

int main() {
    test_kept_by_a_job();
    test_chat_answers_with_logprobs();
    test_failed_extracts();
    test_kept_by_all_jobs();
    test_job_evicted_at_once();
    test_unfinished_jobs();
    test_new_jobs_leave_room();
    test_deleted_jobs();
    test_inputs();
    test_steps();
    test_loaded_job_counts_the_same();
    test_error_text();
    test_new_job_starts_pending();
    test_restored_models();
    if (g_failures) {
        std::printf("%d FAILURE(S)\n", g_failures);
        return 1;
    }
    std::printf("ALL PASS (0 failures)\n");
    return 0;
}
