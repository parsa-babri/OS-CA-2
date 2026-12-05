#include "stages.hpp"

#include "numeric.hpp"
#include "protocol.hpp"

#include <sys/wait.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <utility>

namespace {

// Error codes carried by MsgType::Error.
enum : std::uint32_t {
    kErrProtocol = 1,  // bad / truncated / unexpected message
    kErrOpen = 2,      // path cannot be opened
    kErrRead = 3,      // read error while reading the input file
    kErrParse = 4,     // invalid token or row too long (text has the line number)
    kErrSequence = 5,  // rows out of order or count mismatch
    kErrSend = 6,      // cannot write downstream
    kErrWorker = 7     // a worker failed (text says how)
};

// Reports a failure: stderr for the person
// (best effort: the reader may already be gone). Always returns 1.
int fail(const char* who, int out_fd, std::uint32_t code, const std::string& text) {
    std::fprintf(stderr, "error: [%s] %s\n", who, text.c_str());
    send_message(out_fd, MsgType::Error, encode_error({code, text}));
    return 1;
}

std::string describe(IoStatus st) {
    switch (st) {
        case IoStatus::Eof: return "channel closed before a Done message";
        case IoStatus::Truncated: return "truncated message (premature EOF)";
        case IoStatus::BadMessage: return "invalid message header";
        default: return std::string("read failed: ") + std::strerror(errno);
    }
}

// Closes the FILE and frees the line buffer on every exit path.
struct InputFile {
    std::FILE* f = nullptr;
    char* buf = nullptr;
    std::size_t cap = 0;
    ~InputFile() {
        if (f) std::fclose(f);
        std::free(buf);
    }
};

}  // namespace

// ------------------- Stage 1-------------------------------------------
int run_stage1(int path_read_fd, int to_stage2_fd) {
    MsgType type;
    Bytes payload;
    IoStatus st = recv_message(path_read_fd, type, payload);
    if (st != IoStatus::Ok)
        return fail("stage1", to_stage2_fd, kErrProtocol,
                    st == IoStatus::Eof ? std::string("no path received from main")
                                        : "path message: " + describe(st));
    std::string path;
    if (type != MsgType::Path || !decode_path(payload, path))
        return fail("stage1", to_stage2_fd, kErrProtocol, "malformed path message");

    InputFile in;
    in.f = std::fopen(path.c_str(), "r");
    if (!in.f)
        return fail("stage1", to_stage2_fd, kErrOpen,
                    "cannot open '" + path + "': " + std::strerror(errno));

    std::uint64_t line_no = 0;  // physical line number (blank lines count)
    std::uint64_t seq = 0;      // logical row number (blank lines do not count)
    std::vector<double> values;
    std::string err;
    ssize_t len;
    while ((len = ::getline(&in.buf, &in.cap, in.f)) >= 0) {
        ++line_no;
        std::string line(in.buf, static_cast<std::size_t>(len));
        if (!line.empty() && line.back() == '\n') line.pop_back();

        ParseStatus ps = parse_line(line, values, err);
        if (ps == ParseStatus::Blank) continue;
        if (ps != ParseStatus::Ok)
            return fail("stage1", to_stage2_fd, kErrParse,
                        "line " + std::to_string(line_no) + ": " + err);

        ArrayMsg m;
        m.sequence = seq;
        m.mask = detect_outliers(values);  // values are NOT reordered or changed
        m.values = std::move(values);
        values = std::vector<double>();
        if (!send_message(to_stage2_fd, MsgType::Array, encode_array(m))) {
            std::fprintf(stderr, "error: [stage1] cannot send row %llu: %s\n",
                         static_cast<unsigned long long>(seq), std::strerror(errno));
            return 1;  // the reader is gone: an Error message cannot be delivered
        }
        ++seq;
    }
    if (std::ferror(in.f))  // getline failed for another reason than EOF
        return fail("stage1", to_stage2_fd, kErrRead,
                    "read error on '" + path + "' after line " +
                        std::to_string(line_no) + ": " + std::strerror(errno));

    if (!send_message(to_stage2_fd, MsgType::Done, encode_done(seq))) {
        std::fprintf(stderr, "error: [stage1] cannot send Done: %s\n", std::strerror(errno));
        return 1;
    }
    return 0;
}

// ------------------------Stage 2--------------------------------
int run_stage2(int from_stage1_fd, int to_stage3_fd) {
    std::uint64_t expected = 0;
    for (;;) {
        MsgType type;
        Bytes payload;
        IoStatus st = recv_message(from_stage1_fd, type, payload);
        if (st != IoStatus::Ok)
            return fail("stage2", to_stage3_fd, kErrProtocol, describe(st));

        if (type == MsgType::Array) {
            ArrayMsg m;
            if (!decode_array(payload, m))
                return fail("stage2", to_stage3_fd, kErrProtocol, "malformed Array message");
            if (m.sequence != expected)
                return fail("stage2", to_stage3_fd, kErrSequence,
                            "expected row " + std::to_string(expected) + ", got " +
                                std::to_string(m.sequence));
            normalize_minmax(m.values);  // min/max over ALL n samples; mask untouched
            if (!send_message(to_stage3_fd, MsgType::Array, encode_array(m))) {
                std::fprintf(stderr, "error: [stage2] cannot send row %llu: %s\n",
                             static_cast<unsigned long long>(m.sequence), std::strerror(errno));
                return 1;
            }
            ++expected;
        } else if (type == MsgType::Done) {
            std::uint64_t total = 0;
            if (!decode_done(payload, total))
                return fail("stage2", to_stage3_fd, kErrProtocol, "malformed Done message");
            if (total != expected)
                return fail("stage2", to_stage3_fd, kErrSequence,
                            "Done says " + std::to_string(total) + " rows, received " +
                                std::to_string(expected));
            if (!send_message(to_stage3_fd, MsgType::Done, payload)) {
                std::fprintf(stderr, "error: [stage2] cannot send Done: %s\n", std::strerror(errno));
                return 1;
            }
            // After Done the channel must close cleanly.
            st = recv_message(from_stage1_fd, type, payload);
            if (st != IoStatus::Eof)
                return fail("stage2", to_stage3_fd, kErrProtocol, "data after Done");
            return 0;
        } else if (type == MsgType::Error) {
            // The failure was already reported by its origin: pass it on, byte for byte.
            send_message(to_stage3_fd, MsgType::Error, payload);
            return 1;
        } else {
            return fail("stage2", to_stage3_fd, kErrProtocol, "unexpected message type");
        }
    }
}

// ----------------------------- Stage 3----------------------
namespace {

struct Worker {
    pid_t pid = -1;
    int rfd = -1;  // read end of this worker's private pipe (owned by Stage3)
};

void close_fd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

#ifdef OS_P2_FAULT_WORKER
// Test hook, compiled ONLY with -DOS_P2_FAULT_WORKER=<window id> and
// -DOS_P2_FAULT_KIND=<1|2|3>. It makes one worker misbehave on purpose.
void inject_fault(std::uint64_t window_id, int wfd) {
    if (window_id != OS_P2_FAULT_WORKER) return;
    if (OS_P2_FAULT_KIND == 1) ::_exit(3);                    // non-zero exit, no answer
    if (OS_P2_FAULT_KIND == 2) {                              // truncated answer
        const char junk[20] = {2, 0, 0, 0};
        write_full(wfd, junk, sizeof junk);
        ::_exit(0);
    }
    if (OS_P2_FAULT_KIND == 3) ::_exit(0);                    // exit 0 but no answer
}
#endif

// Child side. Never returns. It keeps ONLY the write end of its own pipe:
// every other descriptor inherited from Stage3 is closed here, otherwise an
// earlier worker would never see EPIPE / EOF.
[[noreturn]] void worker_main(int wfd, int own_rfd, std::vector<Worker>& earlier,
                              int from_stage2_fd, int to_main_fd, const ArrayMsg& row,
                              std::size_t window_size, std::uint64_t window_id) {
    ::close(own_rfd);
    ::close(from_stage2_fd);
    ::close(to_main_fd);
    for (Worker& w : earlier) close_fd(w.rfd);  // read ends of the other workers
    int rc = 1;
    try {
#ifdef OS_P2_FAULT_WORKER
        inject_fault(window_id, wfd);
#endif
        const std::size_t begin = static_cast<std::size_t>(window_id) * window_size;
        WorkerResultMsg r;
        r.window_id = window_id;
        // Reads the ORIGINAL normalized values and mask of THIS window only.
        r.values = repair_window(row.values.data() + begin, row.mask.data() + begin, window_size);
        rc = send_message(wfd, MsgType::WorkerResult, encode_worker_result(r)) ? 0 : 1;
    } catch (...) {
        rc = 1;
    }
    ::close(wfd);
    ::_exit(rc);  // _exit: do not flush or destroy the parent's copied state
}

// waitpid with EINTR retry. True only for a normal exit with status 0.
bool reap_worker(pid_t pid, std::string& err) {
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0) {
        if (errno == EINTR) continue;
        err = std::string("waitpid failed: ") + std::strerror(errno);
        return false;
    }
    if (WIFEXITED(st)) {
        if (WEXITSTATUS(st) == 0) return true;
        err = "worker exited with status " + std::to_string(WEXITSTATUS(st));
        return false;
    }
    if (WIFSIGNALED(st)) err = "worker killed by signal " + std::to_string(WTERMSIG(st));
    else err = "worker ended abnormally";
    return false;
}

// Processes all full windows of one row, at most C workers at a time (Batch
// Processing). On failure everything started is collected before returning.
bool process_row(const ArrayMsg& row, std::size_t window_size, unsigned worker_limit,
                 int from_stage2_fd, int to_main_fd, RowResultMsg& out, std::string& err) {
    const std::size_t k = row.values.size() / window_size;  // full windows only
    out.sequence = row.sequence;
    out.chunks.assign(k, std::vector<double>());

    for (std::size_t first = 0; first < k; first += worker_limit) {
        const std::size_t last = std::min<std::size_t>(k, first + worker_limit);
        std::vector<Worker> batch;
        batch.reserve(last - first);
        bool ok = true;
        std::size_t failed = static_cast<std::size_t>(-1);  // batch index of the first bad answer

        // 1) Create the whole batch: one private pipe + one fork per window.
        for (std::size_t id = first; id < last; ++id) {
            int p[2];
            if (::pipe(p) != 0) {
                err = std::string("pipe failed: ") + std::strerror(errno);
                ok = false;
                break;
            }
            pid_t pid = ::fork();
            if (pid < 0) {
                err = std::string("fork failed: ") + std::strerror(errno);
                ::close(p[0]);
                ::close(p[1]);
                ok = false;
                break;
            }
            if (pid == 0) {
                worker_main(p[1], p[0], batch, from_stage2_fd, to_main_fd, row,
                            window_size, id);
            }
            ::close(p[1]);  // parent: only the reading end is needed
            batch.push_back(Worker{pid, p[0]});
        }

        // 2) Drain every answer, in window order, BEFORE any waitpid.
        //    A worker blocks in write() until its (possibly >64 KiB) answer is read;
        //    waiting for it first would deadlock. After a failure the remaining read
        //    ends are just closed: those workers get EPIPE and exit.
        for (std::size_t i = 0; i < batch.size(); ++i) {
            if (ok) {
                MsgType type;
                Bytes payload;
                WorkerResultMsg r;
                IoStatus st = recv_message(batch[i].rfd, type, payload);
                if (st != IoStatus::Ok) {
                    err = "window " + std::to_string(first + i) + ": " +
                          (st == IoStatus::Eof ? std::string("worker sent no answer")
                                               : describe(st));
                    ok = false;
                    failed = i;
                } else if (type != MsgType::WorkerResult || !decode_worker_result(payload, r)) {
                    err = "window " + std::to_string(first + i) + ": malformed worker answer";
                    ok = false;
                    failed = i;
                } else if (r.window_id != first + i || r.values.size() != window_size) {
                    err = "window " + std::to_string(first + i) + ": wrong window id or size";
                    ok = false;
                    failed = i;
                } else if (recv_message(batch[i].rfd, type, payload) != IoStatus::Eof) {
                    err = "window " + std::to_string(first + i) + ": data after the answer";
                    ok = false;
                    failed = i;
                } else {
                    out.chunks[first + i] = std::move(r.values);
                }
            }
            close_fd(batch[i].rfd);
        }

        // 3) Collect every worker of the batch (no zombies), even after a failure.
        //    The exit status of the worker that gave the bad answer is the likely cause,
        //    so it is appended to the message; other workers only fail because we
        //    closed their pipes (EPIPE), which is not worth reporting.
        for (std::size_t i = 0; i < batch.size(); ++i) {
            std::string e;
            if (reap_worker(batch[i].pid, e)) continue;
            if (ok) {
                err = e;
                ok = false;
            } else if (i == failed) {
                err += " (" + e + ")";
            }
        }
        if (!ok) return false;
    }
    return true;
}

}  // namespace

int run_stage3(int from_stage2_fd, int to_main_fd, std::size_t window_size,
               unsigned worker_limit) {
    std::uint64_t expected = 0;
    for (;;) {
        MsgType type;
        Bytes payload;
        IoStatus st = recv_message(from_stage2_fd, type, payload);
        if (st != IoStatus::Ok) return fail("stage3", to_main_fd, kErrProtocol, describe(st));

        if (type == MsgType::Array) {
            ArrayMsg row;
            if (!decode_array(payload, row))
                return fail("stage3", to_main_fd, kErrProtocol, "malformed Array message");
            if (row.sequence != expected)
                return fail("stage3", to_main_fd, kErrSequence,
                            "expected row " + std::to_string(expected) + ", got " +
                                std::to_string(row.sequence));
            RowResultMsg result;
            std::string err;
            if (!process_row(row, window_size, worker_limit, from_stage2_fd, to_main_fd, result, err))
                return fail("stage3", to_main_fd, kErrWorker,
                            "row " + std::to_string(row.sequence) + ": " + err);
            if (!send_message(to_main_fd, MsgType::RowResult, encode_row_result(result))) {
                std::fprintf(stderr, "error: [stage3] cannot send row %llu: %s\n",
                             static_cast<unsigned long long>(row.sequence), std::strerror(errno));
                return 1;
            }
            ++expected;
        } else if (type == MsgType::Done) {
            std::uint64_t total = 0;
            if (!decode_done(payload, total))
                return fail("stage3", to_main_fd, kErrProtocol, "malformed Done message");
            if (total != expected)
                return fail("stage3", to_main_fd, kErrSequence,
                            "Done says " + std::to_string(total) + " rows, processed " +
                                std::to_string(expected));
            if (!send_message(to_main_fd, MsgType::Done, encode_done(expected))) {
                std::fprintf(stderr, "error: [stage3] cannot send Done: %s\n", std::strerror(errno));
                return 1;
            }
            st = recv_message(from_stage2_fd, type, payload);
            if (st != IoStatus::Eof)
                return fail("stage3", to_main_fd, kErrProtocol, "data after Done");
            return 0;
        } else if (type == MsgType::Error) {
            send_message(to_main_fd, MsgType::Error, payload);
            return 1;
        } else {
            return fail("stage3", to_main_fd, kErrProtocol, "unexpected message type");
        }
    }
}