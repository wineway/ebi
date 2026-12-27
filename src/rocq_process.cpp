#include "ebi/rocq_process.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ebi::rocq {
namespace {
int deadlineMs() {
    auto* setting = std::getenv("EBI_ROCQ_TIMEOUT_MS");
    if (!setting || !*setting)
        return 240000;
    std::string_view s(setting);
    int value{};
    auto end = s.data() + s.size();
    auto parsed = std::from_chars(s.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value < 1 || value > 3600000)
        throw Error("E_ROCQ_TOOL: invalid EBI_ROCQ_TIMEOUT_MS");
    return value;
}
} // namespace

Result runTool(const fs::path& directory, std::vector<std::string> args) {
    using namespace std::chrono;
    auto deadline = steady_clock::now() + milliseconds(deadlineMs());
    if (fs::path(args.front()).has_parent_path())
        args.front() = fs::absolute(args.front()).string();
    std::vector<char*> argv;
    for (auto& arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    int pipefd[2];
    if (pipe(pipefd) != 0)
        throw Error("E_ROCQ_TOOL: cannot open subprocess pipe");
    auto pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        throw Error("E_ROCQ_TOOL: cannot start proof tool");
    }
    if (!pid) {
        close(pipefd[0]);
        if (setpgid(0, 0) || chdir(directory.c_str()) || dup2(pipefd[1], STDOUT_FILENO) < 0 ||
            dup2(pipefd[1], STDERR_FILENO) < 0)
            _exit(126);
        close(pipefd[1]);
        for (auto name : {"ROCQPATH", "COQPATH", "COQLIB", "COQCORELIB", "ROCQLIB",
                          "ROCQRUNTIMELIB", "ROCQ_PRECMD", "COQEXTRAFLAGS", "ROCQEXTRAFLAGS",
                          "OCAMLPATH", "OCAMLFIND_CONF", "OCAMLTOP_INCLUDE_PATH", "OCAMLLIB",
                          "XDG_DATA_DIRS", "XDG_DATA_HOME", "XDG_CONFIG_HOME"})
            unsetenv(name);
        setenv("HOME", directory.c_str(), 1);
        setenv("TMPDIR", directory.c_str(), 1);
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    close(pipefd[1]);
    setpgid(pid, pid);
    Result result{};
    int status{};
    pollfd fd{pipefd[0], POLLIN, 0};
    // Do not block in waitpid after EOF. A broken worker can close its
    // output and then hang, or leave a pipe open in another process.
    try {
        for (;;) {
            auto left = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
            if (left <= 0)
                throw Error("E_ROCQ_TIMEOUT: timed out waiting for " + args.front());
            if (fd.fd < 0) {
                auto finished = waitpid(pid, &status, WNOHANG);
                if (finished == pid)
                    break;
                if (finished < 0 && errno != EINTR)
                    throw Error("E_ROCQ_TOOL: cannot collect proof tool status");
            }
            int count = poll(&fd, 1, fd.fd < 0 ? 5 : static_cast<int>(left));
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0)
                throw Error("E_ROCQ_TOOL: cannot monitor proof tool");
            if (!count)
                continue;
            char buf[8192];
            auto n = read(fd.fd, buf, sizeof(buf));
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0)
                throw Error("E_ROCQ_TOOL: cannot read proof tool output");
            if (!n) {
                close(fd.fd);
                fd.fd = -1;
                continue;
            }
            result.output.append(buf, static_cast<size_t>(n));
            if (result.output.size() > 8 * 1024 * 1024)
                throw Error("E_ROCQ_TOOL: excessive proof tool output");
        }
    } catch (...) {
        if (fd.fd >= 0)
            close(fd.fd);
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        throw;
    }
    result.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return result;
}
} // namespace ebi::rocq
