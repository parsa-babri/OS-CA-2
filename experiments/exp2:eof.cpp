#include <cstdio>
#include <cstring>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc != 2 || (argv[1][0] != 'A' && argv[1][0] != 'B')) {
        std::fprintf(stderr, "usage: %s A|B\n", argv[0]);
        return 2;
    }
    const bool close_parent_write = (argv[1][0] == 'B');

    int fds[2];
    if (pipe(fds) != 0) { std::perror("pipe"); return 1; }

    pid_t pid = fork();
    if (pid < 0) { std::perror("fork"); return 1; }
    if (pid == 0) {
        close(fds[0]);
        const char msg[] = "hello from child\n";
        if (write(fds[1], msg, sizeof msg - 1) < 0) _exit(1);
        close(fds[1]);
        _exit(0);          // the child's write end is closed now
    }

    if (close_parent_write) close(fds[1]);

    for (;;) {
        struct pollfd p = {fds[0], POLLIN, 0};
        int r = poll(&p, 1, 3000);
        if (r == 0) {
            std::printf("TIMEOUT: nothing arrived for 3 s -> read() would block forever\n");
            break;
        }
        char buf[64];
        ssize_t n = read(fds[0], buf, sizeof buf);
        if (n > 0) {
            std::printf("got %zd bytes: %.*s", n, static_cast<int>(n), buf);
        } else if (n == 0) {
            std::printf("EOF (read returned 0)\n");
            break;
        } else {
            std::perror("read");
            break;
        }
    }
    waitpid(pid, nullptr, 0);   // the child has already exited, this returns at once
    return 0;
}