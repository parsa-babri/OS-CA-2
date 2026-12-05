// TEMPORARY plumbing stubs for step 4.
#include "stages.hpp"

#include "protocol.hpp"

#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <string>
#include <unistd.h>

namespace {

void dump_fds(const char* who) {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return;
    int self = dirfd(d);
    std::string s;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        if (std::atoi(e->d_name) == self) continue;
        s += ' ';
        s += e->d_name;
    }
    closedir(d);
    std::fprintf(stderr, "[%s pid=%d ppid=%d] open fds:%s\n", who, (int)getpid(),
                 (int)getppid(), s.c_str());
}

// Relays messages until Done; EOF before Done is a failure.
int relay(int in_fd, int out_fd) {
    for (;;) {
        MsgType t;
        Bytes p;
        if (recv_message(in_fd, t, p) != IoStatus::Ok) return 1;
        if (!send_message(out_fd, t, p)) return 1;
        if (t == MsgType::Done) return 0;
    }
}

}  // namespace

int run_stage1(int path_read_fd, int to_stage2_fd) {
    dump_fds("stage1");
    MsgType t;
    Bytes p;
    if (recv_message(path_read_fd, t, p) != IoStatus::Ok || t != MsgType::Path) return 1;
    std::string path;
    if (!decode_path(p, path)) return 1;
    std::fprintf(stderr, "[stage1] got path '%s'\n", path.c_str());
    if (access(path.c_str(), R_OK) != 0) {
        std::fprintf(stderr, "[stage1] cannot read '%s'\n", path.c_str());
        return 1;  // no Done is sent: downstream sees a premature EOF
    }
    return send_message(to_stage2_fd, MsgType::Done, encode_done(0)) ? 0 : 1;
}

int run_stage2(int from_stage1_fd, int to_stage3_fd) {
    dump_fds("stage2");
    return relay(from_stage1_fd, to_stage3_fd);
}

int run_stage3(int from_stage2_fd, int to_main_fd, std::size_t window_size,
               unsigned worker_limit) {
    dump_fds("stage3");
    std::fprintf(stderr, "[stage3] inherited W=%zu C=%u\n", window_size, worker_limit);
    return relay(from_stage2_fd, to_main_fd);
}