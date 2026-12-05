#include "stages.hpp"

#include "numeric.hpp"
#include "protocol.hpp"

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
    kErrSend = 6       // cannot write downstream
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

// ---------------------------------------------------------------- Stage 1
int run_stage1(int path_read_fd, int to_stage2_fd) {
    MsgType type;
    Bytes payload;
    IoStatus st = recv_message(path_read_fd, type, payload);
    if (st != IoStatus::Ok)
        return fail("stage1", to_stage2_fd, kErrProtocol, "path message: " + describe(st));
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

// ---------------------------------------------------------------- Stage 3
// TEMPORARY debug version: it only prints what it receives.
int run_stage3(int from_stage2_fd, int to_main_fd, std::size_t window_size,
               unsigned worker_limit) {
    (void)window_size;
    (void)worker_limit;
    for (;;) {
        MsgType type;
        Bytes payload;
        IoStatus st = recv_message(from_stage2_fd, type, payload);
        if (st != IoStatus::Ok) return fail("stage3", to_main_fd, kErrProtocol, describe(st));
        if (type == MsgType::Array) {
            ArrayMsg m;
            if (!decode_array(payload, m)) return fail("stage3", to_main_fd, kErrProtocol, "bad Array");
            double mn = m.values[0], mx = m.values[0];
            std::size_t out = 0;
            for (std::size_t i = 0; i < m.values.size(); ++i) {
                if (m.values[i] < mn) mn = m.values[i];
                if (m.values[i] > mx) mx = m.values[i];
                out += m.mask[i];
            }
            std::fprintf(stderr, "[stage3-debug] row %llu: n=%zu min=%.6f max=%.6f outliers=%zu first=%.6f\n",
                         static_cast<unsigned long long>(m.sequence), m.values.size(), mn, mx, out,
                         m.values[0]);
        } else if (type == MsgType::Done) {
            return send_message(to_main_fd, MsgType::Done, encode_done(0)) ? 0 : 1;
        } else if (type == MsgType::Error) {
            send_message(to_main_fd, MsgType::Error, payload);
            return 1;
        } else {
            return fail("stage3", to_main_fd, kErrProtocol, "unexpected message type");
        }
    }
}