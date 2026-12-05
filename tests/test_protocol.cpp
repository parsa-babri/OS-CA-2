#include "protocol.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                 \
        }                                                                 \
    } while (0)

static void write_raw_header(int fd, std::uint32_t type, std::uint64_t len) {
    std::uint8_t h[12];
    for (int i = 0; i < 4; ++i) h[i] = static_cast<std::uint8_t>(type >> (8 * i));
    for (int i = 0; i < 8; ++i) h[4 + i] = static_cast<std::uint8_t>(len >> (8 * i));
    CHECK(write_full(fd, h, sizeof h));
}

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    MsgType t;
    Bytes b;

    // 1) رفت‌وبرگشت کوچک + EOF تمیز
    {
        int p[2];
        CHECK(pipe(p) == 0);
        ArrayMsg a{7, {1.5, -2.0, 1e-3}, {0, 1, 0}};
        CHECK(send_message(p[1], MsgType::Array, encode_array(a)));
        CHECK(recv_message(p[0], t, b) == IoStatus::Ok);
        CHECK(t == MsgType::Array);
        ArrayMsg a2;
        CHECK(decode_array(b, a2));
        CHECK(a2.sequence == 7 && a2.values == a.values && a2.mask == a.mask);
        close(p[1]);
        CHECK(recv_message(p[0], t, b) == IoStatus::Eof);
        close(p[0]);
    }

    // 2) هدر ناقص ← Truncated
    {
        int p[2];
        CHECK(pipe(p) == 0);
        std::uint8_t part[5] = {2, 0, 0, 0, 1};
        CHECK(write_full(p[1], part, sizeof part));
        close(p[1]);
        CHECK(recv_message(p[0], t, b) == IoStatus::Truncated);
        close(p[0]);
    }

    // 3) payload ناقص ← Truncated
    {
        int p[2];
        CHECK(pipe(p) == 0);
        write_raw_header(p[1], 2, 100);
        std::uint8_t part[10] = {0};
        CHECK(write_full(p[1], part, sizeof part));
        close(p[1]);
        CHECK(recv_message(p[0], t, b) == IoStatus::Truncated);
        close(p[0]);
    }

    // 4) طول نامعتبر و type نامعتبر ← BadMessage
    {
        int p[2];
        CHECK(pipe(p) == 0);
        write_raw_header(p[1], 2, 1ull << 40);
        CHECK(recv_message(p[0], t, b) == IoStatus::BadMessage);
        close(p[0]);
        close(p[1]);
        CHECK(pipe(p) == 0);
        write_raw_header(p[1], 99, 0);
        CHECK(recv_message(p[0], t, b) == IoStatus::BadMessage);
        close(p[0]);
        close(p[1]);
    }

    // 5) خواننده بسته شده ← write_full با EPIPE شکست بخورد، نه اینکه پردازه بمیرد
    {
        int p[2];
        CHECK(pipe(p) == 0);
        close(p[0]);
        CHECK(!send_message(p[1], MsgType::Done, encode_done(1)));
        CHECK(errno == EPIPE);
        close(p[1]);
    }

    // 6) payload خراب: n با اندازه‌ی واقعی نمی‌خواند
    {
        ArrayMsg a{0, {1, 2, 3}, {0, 0, 0}};
        Bytes enc = encode_array(a);
        enc.pop_back();
        ArrayMsg out;
        CHECK(!decode_array(enc, out));
    }

    // 7) پیام بزرگ‌تر از ظرفیت pipe (۶۴KB) بین دو پردازه
    {
        int p[2];
        CHECK(pipe(p) == 0);
        ArrayMsg big;
        big.sequence = 42;
        for (std::size_t i = 0; i < kMaxSamples; ++i) {
            big.values.push_back(static_cast<double>(i) * 0.123456789);
            big.mask.push_back(static_cast<std::uint8_t>(i % 2));
        }
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            close(p[0]);
            bool ok = send_message(p[1], MsgType::Array, encode_array(big));
            _exit(ok ? 0 : 1);
        }
        close(p[1]);
        CHECK(recv_message(p[0], t, b) == IoStatus::Ok);
        ArrayMsg got;
        CHECK(decode_array(b, got));
        CHECK(got.sequence == 42 && got.values == big.values && got.mask == big.mask);
        close(p[0]);
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    std::puts("protocol: all tests passed");
    return 0;
}