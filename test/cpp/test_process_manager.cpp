#include <lemon/utils/process_manager.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>

#include <poll.h>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

using lemon::utils::ProcessHandle;
using lemon::utils::ProcessManager;

namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(const char* name, bool condition) {
    std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", name);
    if (!condition) {
        ++failures;
    }
}

ProcessHandle make_handle(pid_t pid) {
    return {nullptr, static_cast<int>(pid)};
}

pid_t spawn_exiting_child(int exit_code) {
    const pid_t pid = fork();
    if (pid == 0) {
        _exit(exit_code);
    }
    return pid;
}

pid_t spawn_running_child() {
    const pid_t pid = fork();
    if (pid == 0) {
        for (;;) {
            pause();
        }
    }
    return pid;
}

bool is_zombie(pid_t pid) {
    std::ifstream stat_file("/proc/" + std::to_string(pid) + "/stat");
    std::string stat_line;
    if (!std::getline(stat_file, stat_line)) {
        return false;
    }

    const auto close_paren = stat_line.rfind(')');
    return close_paren != std::string::npos &&
           close_paren + 2 < stat_line.size() &&
           stat_line[close_paren + 2] == 'Z';
}

bool wait_for_zombie(pid_t pid, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        if (is_zombie(pid)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);

    return is_zombie(pid);
}

void kill_and_reap(pid_t pid) {
    if (pid <= 0) {
        return;
    }

    ::kill(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
}

bool wait_for_input(int fd, int timeout_ms = 5000) {
    pollfd descriptor{fd, POLLIN, 0};
    int result;
    do {
        result = poll(&descriptor, 1, timeout_ms);
    } while (result < 0 && errno == EINTR);
    return result > 0;
}

int launch_from_worker_thread_and_wait(const std::string& test_executable,
                                       const std::string& lifetime_fd) {
    // Exec keeps an ignored signal ignored, so a child that does not reset
    // SIGTERM outlives this process.
    std::signal(SIGTERM, SIG_IGN);
    // Exec keeps the signal mask as well, so a child that does not unblock
    // SIGTERM never gets it.
    std::thread([test_executable, lifetime_fd]() {
        sigset_t sigterm;
        sigemptyset(&sigterm);
        sigaddset(&sigterm, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &sigterm, nullptr);
        ProcessManager::start_process(
            test_executable, {"--report-pid-and-wait", lifetime_fd});
    }).detach();
    // With this thread gone too, only what start_process() keeps for the child
    // is left. Without that, this process ends and takes the child with it.
    pthread_exit(nullptr);
}

int report_pid_and_wait(int lifetime_fd) {
    const pid_t self = getpid();
    if (write(lifetime_fd, &self, sizeof(self)) != sizeof(self)) {
        return 2;
    }
    for (;;) {
        pause();
    }
}

// The parent and its child both hold the write end of the pipe, so the read
// end reaches end of file only once both are gone.
void check_child_dies_with_killed_parent(const char* test_executable) {
    int lifetime_pipe[2];
    if (pipe(lifetime_pipe) != 0) {
        check("create lifetime pipe", false);
        return;
    }

    const std::string lifetime_fd = std::to_string(lifetime_pipe[1]);
    const pid_t parent = fork();
    if (parent == 0) {
        close(lifetime_pipe[0]);
        execl(test_executable, test_executable, "--launch-from-worker-thread",
              lifetime_fd.c_str(), nullptr);
        _exit(127);
    }
    close(lifetime_pipe[1]);

    pid_t child = -1;
    const bool child_started =
        wait_for_input(lifetime_pipe[0]) &&
        read(lifetime_pipe[0], &child, sizeof(child)) == sizeof(child);
    check("worker-thread child of the parent process starts", child_started);

    check("child outlives the threads that launched it",
          child_started && !wait_for_input(lifetime_pipe[0], 100));

    kill_and_reap(parent);
    char byte;
    const bool child_gone = wait_for_input(lifetime_pipe[0]) &&
                            read(lifetime_pipe[0], &byte, 1) == 0;
    check("child launched by a worker thread dies when its parent process is killed",
          child_started && child_gone);
    if (child_started && !child_gone) {
        ::kill(child, SIGKILL);
    }
    close(lifetime_pipe[0]);
}

void check_exit_code_reaches_the_owner() {
    const ProcessHandle child =
        ProcessManager::start_process("sh", {"-c", "exit 7"});
    const bool zombie = wait_for_zombie(child.pid, std::chrono::seconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    check("reap_process() returns the exit code of a started child",
          zombie && ProcessManager::reap_process(child) == 7);
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc == 3 && std::string(argv[1]) == "--transient-thread-child") {
        std::ofstream ready_file(argv[2]);
        if (!ready_file) {
            return 2;
        }
        ready_file << "ready";
        ready_file.close();
        for (;;) {
            pause();
        }
    }

    if (argc == 3 && std::string(argv[1]) == "--launch-from-worker-thread") {
        return launch_from_worker_thread_and_wait(argv[0], argv[2]);
    }
    if (argc == 3 && std::string(argv[1]) == "--report-pid-and-wait") {
        return report_pid_and_wait(std::stoi(argv[2]));
    }

    {
        const pid_t child = spawn_exiting_child(42);
        check("fork exited child", child > 0);

        if (child > 0) {
            const bool zombie = wait_for_zombie(child, std::chrono::seconds(5));
            check("child reaches zombie state without reaping", zombie);

            if (zombie) {
                const ProcessHandle handle = make_handle(child);
                check("is_running() returns false for zombie",
                      !ProcessManager::is_running(handle));
                check("reap_process() preserves exit code 42",
                      ProcessManager::reap_process(handle) == 42);
            } else {
                kill_and_reap(child);
            }
        }
    }

    {
        const pid_t child = spawn_running_child();
        check("fork running child", child > 0);

        if (child > 0) {
            const ProcessHandle handle = make_handle(child);
            check("is_running() returns true for running child",
                  ProcessManager::is_running(handle));
            check("reap_process() does not reap running child",
                  ProcessManager::reap_process(handle) == -1);
            kill_and_reap(child);
        }
    }

    {
        ProcessHandle child = make_handle(-1);
        bool child_ready = false;
        const fs::path ready_path = fs::temp_directory_path() /
            ("lemonade-process-parent-" + std::to_string(getpid()));
        const std::string test_executable = argv[0];
        unlink(ready_path.c_str());
        std::thread launcher([&child, &child_ready, &ready_path, &test_executable]() {
            child = ProcessManager::start_process(
                test_executable,
                {"--transient-thread-child", ready_path.string()});
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(5);
            do {
                if (access(ready_path.c_str(), F_OK) == 0) {
                    child_ready = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            } while (std::chrono::steady_clock::now() < deadline);
        });
        launcher.join();

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        check("transient-thread child reaches exec", child_ready);
        check("child launched by transient thread stays alive",
              ProcessManager::is_running(child));
        kill_and_reap(child.pid);
        unlink(ready_path.c_str());
    }

    check_child_dies_with_killed_parent(argv[0]);
    check_exit_code_reaches_the_owner();

    check("is_running() rejects PID 0",
          !ProcessManager::is_running(make_handle(0)));
    check("is_running() rejects negative PID",
          !ProcessManager::is_running(make_handle(-1)));
    check("is_running() rejects non-existent PID",
          !ProcessManager::is_running(
              make_handle(std::numeric_limits<int>::max())));

    if (failures == 0) {
        std::printf("\nAll process_manager tests passed\n");
        return 0;
    }

    std::printf("\n%d process_manager test(s) failed\n", failures);
    return 1;
}
