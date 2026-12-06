#include <cerrno>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static const size_t kTotal = 200000;

int main(int argc, char** argv) {
    if (argc != 2 || (argv[1][0] != 'A' && argv[1][0] != 'B')) {
        std::fprintf(stderr, "usage: %s A|B\n", argv[0]);
        return 2;
    }
    const bool wait_first = (argv[1][0] == 'A');

    int fds[2];
    if (pipe(fds) != 0) { std::perror("pipe"); return 1; }

    pid_t pid = fork();
    if (pid < 0) { std::perror("fork"); return 1; }
    if (pid == 0) {
        close(fds[0]);
        char chunk[1000];
        for (size_t i = 0; i < sizeof chunk; ++i) chunk[i] = 'x';
        size_t left = kTotal;
        while (left > 0) {
            size_t n = left < sizeof chunk ? left : sizeof chunk;
            ssize_t w = write(fds[1], chunk, n);   // blocks when the pipe is full
            if (w < 0) { if (errno == EINTR) continue; _exit(1); }
            left -= static_cast<size_t>(w);
        }
        close(fds[1]);
        _exit(0);
    }

    close(fds[1]);   // the parent only reads

    if (wait_first) {
        int status = 0;
        bool done = false;
        for (int i = 0; i < 30 && !done; ++i) {      // 30 * 100 ms = 3 s
            if (waitpid(pid, &status, WNOHANG) == pid) done = true;
            else usleep(100 * 1000);
        }
        if (!done) {
            int queued = 0;
            ioctl(fds[0], FIONREAD, &queued);
            std::printf("HANG: child did not finish within 3 s\n");
            std::printf("bytes sitting in the pipe: %d (the child wrote this much, then blocked)\n", queued);
            std::ifstream st("/proc/" + std::to_string(pid) + "/stat");
            std::string pidstr, comm, state;
            st >> pidstr >> comm >> state;
            std::printf("child state: %s (R=running S=sleeping Z=zombie)\n", state.c_str());
            std::ifstream wc("/proc/" + std::to_string(pid) + "/wchan");
            std::string where;
            wc >> where;
            std::printf("child is sleeping in kernel function: %s\n", where.c_str());
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            return 0;
        }
        std::printf("child finished first, status=%d\n", status);
    }

    size_t total = 0;
    char buf[4096];
    for (;;) {
        ssize_t n = read(fds[0], buf, sizeof buf);
        if (n > 0) total += static_cast<size_t>(n);
        else if (n == 0) break;
        else if (errno != EINTR) { std::perror("read"); break; }
    }
    std::printf("read %zu bytes until EOF\n", total);
    if (!wait_first) {
        int status = 0;
        waitpid(pid, &status, 0);
        std::printf("waitpid after the drain: child exit status=%d\n", status);
    }
    return 0;
}