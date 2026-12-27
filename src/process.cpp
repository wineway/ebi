#include "ebi/driver.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sys/wait.h>
#include <unistd.h>

namespace ebi {
TempDir::TempDir(const fs::path& parent) {
    auto path = (parent / "ebi.XXXXXXXX").string();
    if (!mkdtemp(path.data()))
        throw Error("cannot create temporary directory: " + std::string(strerror(errno)));
    path_ = path;
}
TempDir::~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
}
std::string executable(const char* variable, const char* fallback) {
    if (auto p = std::getenv(variable); p && *p)
        return p;
    return fallback;
}
void writeFile(const fs::path& path, std::string_view data) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(data.data(), static_cast<std::streamsize>(data.size()));
    stream.close();
    if (!stream)
        throw Error("could not write " + path.string());
}
// Use an argv vector throughout. Neither source names nor user terms are shell code.
Result process(std::vector<std::string> command) {
    std::vector<char*> args;
    for (auto& s : command)
        args.push_back(s.data());
    args.push_back(nullptr);
    int fds[2]{};
    if (pipe(fds) < 0)
        throw Error("cannot create subprocess pipe");
    auto pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        throw Error("cannot start subprocess");
    }
    if (!pid) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0 || dup2(fds[1], STDERR_FILENO) < 0)
            _exit(126);
        close(fds[1]);
        execvp(args.front(), args.data());
        std::fprintf(stderr, "cannot run %s: %s\n", args.front(), strerror(errno));
        _exit(127);
    }
    Result result{};
    close(fds[1]);
    char buf[8192];
    for (;;) {
        auto count = read(fds[0], buf, sizeof(buf));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        result.output.append(buf, static_cast<size_t>(count));
    }
    close(fds[0]);
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            throw Error("cannot wait for subprocess");
    result.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return result;
}
} // namespace ebi
