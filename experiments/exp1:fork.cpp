#include <cstdio>
#include <sys/wait.h>
#include <unistd.h>

int main() {
    int x = 10;
    std::printf("before fork: x=%d addr=%p\n", x, static_cast<void*>(&x));
    std::fflush(stdout);

    pid_t pid = fork();
    if (pid < 0) { std::perror("fork"); return 1; }

    if (pid == 0) {
        x = 99;
        std::printf("child : x=%d addr=%p\n", x, static_cast<void*>(&x));
        std::fflush(stdout);
        _exit(0);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    std::printf("parent: x=%d addr=%p\n", x, static_cast<void*>(&x));
    return 0;
}