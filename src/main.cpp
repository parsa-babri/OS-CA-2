#include "protocol.hpp"
#include "stages.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr std::size_t kDefaultWindow = 44100;
constexpr unsigned kDefaultWorkers = 4;
constexpr const char* kOutputName = "output.txt";

struct Config {
    std::string path;
    std::size_t window = kDefaultWindow;
    unsigned workers = kDefaultWorkers;
};

// Strict decimal parser: only digits, no sign, no decimal point, in [lo, hi].
bool parse_uint_arg(const char* s, unsigned long lo, unsigned long hi,
                    unsigned long& out) {
    if (s == nullptr || *s == '\0') return false;
    unsigned long v = 0;
    for (const char* p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + static_cast<unsigned long>(*p - '0');
        if (v > hi) return false;  // stops overflow too, since hi is small
    }
    if (v < lo) return false;
    out = v;
    return true;
}

bool parse_args(int argc, char* argv[], Config& cfg, std::string& err) {
    if (argc < 2 || argc > 4) {
        err = "expected 1 to 3 arguments";
        return false;
    }
    cfg.path = argv[1];
    if (cfg.path.empty()) {
        err = "input path is empty";
        return false;
    }
    unsigned long v = 0;
    if (argc >= 3) {
        if (!parse_uint_arg(argv[2], 2, 44100, v)) {
            err = "window size W must be a decimal integer in [2, 44100]";
            return false;
        }
        cfg.window = v;
    }
    if (argc == 4) {
        if (!parse_uint_arg(argv[3], 1, 4, v)) {
            err = "worker limit C must be a decimal integer in [1, 4]";
            return false;
        }
        cfg.workers = static_cast<unsigned>(v);
    }
    return true;
}

// ---- pipes -----------------------------------------------------------
enum PipeId { kPath = 0, kS12 = 1, kS23 = 2, kS3M = 3, kPipeCount = 4 };
// fds[id][0] = read end, fds[id][1] = write end

void close_fd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

void close_all(int (&fds)[kPipeCount][2]) {
    for (auto& p : fds) {
        close_fd(p[0]);
        close_fd(p[1]);
    }
}

// Closes every pipe end except the (at most two) ends this process needs.
void close_all_except(int (&fds)[kPipeCount][2], int keep_a, int keep_b) {
    for (auto& p : fds)
        for (int& fd : p)
            if (fd >= 0 && fd != keep_a && fd != keep_b) {
                ::close(fd);
                fd = -1;  // kept ends stay valid for the caller
            }
}

// Forks a Stage. The child drops all unrelated descriptors, runs fn and
// leaves with _exit (never exit: it must not flush/run the parent's state).
template <class Fn>
pid_t spawn_stage(int (&fds)[kPipeCount][2], int keep_a, int keep_b, Fn fn) {
    pid_t pid = ::fork();
    if (pid != 0) return pid;  // parent (or -1 on failure)
    close_all_except(fds, keep_a, keep_b);
    int rc = 1;
    try {
        rc = fn();
    } catch (...) {
        rc = 1;
    }
    ::_exit(rc);
}

// Waits for one child (retrying on EINTR). True only for a normal exit(0).
bool reap(pid_t pid, const char* name) {
    if (pid <= 0) return true;  // never started
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0) {
        if (errno == EINTR) continue;
        std::perror("waitpid");
        return false;
    }
    if (WIFEXITED(st)) {
        if (WEXITSTATUS(st) == 0) return true;
        std::cerr << "error: " << name << " exited with status "
                  << WEXITSTATUS(st) << "\n";
        return false;
    }
    if (WIFSIGNALED(st))
        std::cerr << "error: " << name << " killed by signal " << WTERMSIG(st) << "\n";
    return false;
}

// ---- safe output -----------------------------------------------------
// Results go to a temporary file in the current directory (same file system
// as output.txt, so rename() is atomic). Only commit() publishes it; in every
// other case the destructor deletes it and an existing output.txt is untouched.
class TempOutput {
public:
    TempOutput() = default;
    TempOutput(const TempOutput&) = delete;
    TempOutput& operator=(const TempOutput&) = delete;
    ~TempOutput() { discard(); }

    bool open() {
        char tmpl[] = "output.txt.tmp.XXXXXX";
        int fd = ::mkstemp(tmpl);  // unique name, created with O_EXCL, mode 0600
        if (fd < 0) {
            std::cerr << "error: cannot create temporary output file: "
                      << std::strerror(errno) << "\n";
            return false;
        }
        name_ = tmpl;
        file_ = ::fdopen(fd, "w");
        if (!file_) {
            std::cerr << "error: fdopen failed: " << std::strerror(errno) << "\n";
            ::close(fd);
            discard();
            return false;
        }
        return true;
    }

    // One ROW record followed by its CHUNK records, "%.6f" for every value.
    bool write_row(const RowResultMsg& rr) {
        std::fprintf(file_, "ROW %llu %zu\n", static_cast<unsigned long long>(rr.sequence),
                     rr.chunks.size());
        for (std::size_t id = 0; id < rr.chunks.size(); ++id) {
            std::fprintf(file_, "CHUNK %zu", id);
            for (double v : rr.chunks[id]) std::fprintf(file_, " %.6f", v);
            std::fputc('\n', file_);
        }
        return !std::ferror(file_);
    }

    // Flush -> fsync -> close -> rename. Any failure removes the temp file.
    bool commit(const char* final_name) {
        bool ok = std::fflush(file_) == 0;
        if (ok) ok = ::fsync(::fileno(file_)) == 0;
        if (ok) ok = ::fchmod(::fileno(file_), 0644) == 0;  // mkstemp made it 0600
        if (std::fclose(file_) != 0) ok = false;           // the buffer may fail here
        file_ = nullptr;
        if (!ok) {
            std::cerr << "error: cannot write the output file: " << std::strerror(errno) << "\n";
            discard();
            return false;
        }
        if (::rename(name_.c_str(), final_name) != 0) {
            std::cerr << "error: cannot replace " << final_name << ": "
                      << std::strerror(errno) << "\n";
            discard();
            return false;
        }
        name_.clear();  // published: nothing left to delete
        return true;
    }

    void discard() {
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
        if (!name_.empty()) {
            ::unlink(name_.c_str());
            name_.clear();
        }
    }

private:
    std::FILE* file_ = nullptr;
    std::string name_;
};

}  // namespace

int main(int argc, char* argv[]) {
    Config cfg;
    std::string err;
    if (!parse_args(argc, argv, cfg, err)) {
        std::cerr << "error: " << err << "\n"
                  << "usage: " << argv[0] << " input.txt [W [C]]\n";
        return 2;
    }

    // A dead reader must give EPIPE from write(), not kill the process.
    // The setting is inherited by every child.
    std::signal(SIGPIPE, SIG_IGN);

    // 1) All four pipes are created BEFORE the first fork.
    int fds[kPipeCount][2];
    for (auto& p : fds) p[0] = p[1] = -1;
    for (auto& p : fds) {
        if (::pipe(p) != 0) {
            std::perror("pipe");
            close_all(fds);
            return 1;
        }
    }

    // 2) Fork the three Stages. Each is a direct child of main (siblings).
    //    main keeps every descriptor until the last fork, because a Stage
    //    that is not forked yet still needs to inherit its own two ends.
    pid_t pid1 = spawn_stage(fds, fds[kPath][0], fds[kS12][1],
                             [&] { return run_stage1(fds[kPath][0], fds[kS12][1]); });
    pid_t pid2 = -1, pid3 = -1;
    if (pid1 > 0)
        pid2 = spawn_stage(fds, fds[kS12][0], fds[kS23][1],
                           [&] { return run_stage2(fds[kS12][0], fds[kS23][1]); });
    if (pid2 > 0)
        pid3 = spawn_stage(fds, fds[kS23][0], fds[kS3M][1], [&] {
            return run_stage3(fds[kS23][0], fds[kS3M][1], cfg.window, cfg.workers);
        });
    if (pid1 < 0 || pid2 < 0 || pid3 < 0) {
        std::perror("fork");
        // Closing everything lets already started Stages see EOF/EPIPE and stop.
        close_all(fds);
        reap(pid1, "stage1");
        reap(pid2, "stage2");
        reap(pid3, "stage3");
        return 1;
    }

    // 3) main keeps ONLY: write end of the path pipe, read end of the result pipe.
    int path_w = fds[kPath][1];
    int result_r = fds[kS3M][0];
    close_all_except(fds, path_w, result_r);

    // 4) The temporary output file is opened only NOW, after the last fork, so
    //    that its descriptor is never inherited by a Stage (or a worker).
    TempOutput out;
    bool ok = out.open();

    // 5) Send the path, then close the write end so Stage1 can see EOF.
    //    (If the file could not be created, Stage1 sees EOF without a path and fails.)
    if (ok) {
        ok = send_message(path_w, MsgType::Path, encode_path(cfg.path));
        if (!ok) std::perror("send path");
    }
    ::close(path_w);

    // 6) Read results until a valid Done.
    std::uint64_t rows_received = 0, rows_declared = 0;
    bool got_done = false;
    while (ok && !got_done) {
        MsgType type;
        Bytes payload;
        IoStatus st = recv_message(result_r, type, payload);
        if (st != IoStatus::Ok) {
            std::cerr << "error: result channel ended without a valid Done (status "
                      << static_cast<int>(st) << ")\n";
            ok = false;
        } else if (type == MsgType::RowResult) {
            RowResultMsg rr;
            bool good = decode_row_result(payload, rr) && rr.sequence == rows_received;
            for (const auto& c : rr.chunks)
                if (c.size() != cfg.window) good = false;  // every chunk has exactly W values
            if (!good) {
                std::cerr << "error: invalid RowResult for row " << rows_received << "\n";
                ok = false;
            } else if (!out.write_row(rr)) {
                std::cerr << "error: cannot write the output file: "
                          << std::strerror(errno) << "\n";
                ok = false;
            } else {
                ++rows_received;
            }
        } else if (type == MsgType::Done) {
            if (!decode_done(payload, rows_declared)) {
                std::cerr << "error: malformed Done message\n";
                ok = false;
            } else {
                got_done = true;
            }
        } else if (type == MsgType::Error) {
            ErrorMsg em;
            if (decode_error(payload, em))
                std::cerr << "error: pipeline aborted (code " << em.code << "): "
                          << em.text << "\n";
            else
                std::cerr << "error: malformed Error message\n";
            ok = false;
        } else {
            std::cerr << "error: unexpected message type "
                      << static_cast<unsigned>(type) << "\n";
            ok = false;
        }
    }
    if (ok && rows_declared != rows_received) {
        std::cerr << "error: Done declares " << rows_declared << " rows, received "
                  << rows_received << "\n";
        ok = false;
    }
    if (ok) {  // after Done the channel must close cleanly
        MsgType type;
        Bytes payload;
        if (recv_message(result_r, type, payload) != IoStatus::Eof) {
            std::cerr << "error: unexpected data after Done\n";
            ok = false;
        }
    }

    // Close our read end BEFORE waiting: if we stopped reading early, a Stage
    // blocked in write() gets EPIPE instead of waiting for us forever.
    ::close(result_r);

    // 7) Collect every child, even after an error (no zombies).
    bool r1 = reap(pid1, "stage1");
    bool r2 = reap(pid2, "stage2");
    bool r3 = reap(pid3, "stage3");

    // 8) Success needs ALL of: valid Done + matching count + clean EOF (ok) and
    //    exit status 0 from every Stage. Only then is the file published.
    if (!(ok && r1 && r2 && r3)) {
        out.discard();  // delete the temporary file; output.txt stays as it was
        return 1;
    }
    if (!out.commit(kOutputName)) return 1;
    return 0;
}