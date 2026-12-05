#include "protocol.hpp"

// TODO: Implement the communication protocol you design.


#include <cerrno>
#include <cstring>
#include <unistd.h>
#include <utility>

namespace {

void put_u32(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_u64(Bytes& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_f64(Bytes& b, double d) {
    std::uint64_t u;
    std::memcpy(&u, &d, sizeof u);
    put_u64(b, u);
}


class Reader {
public:
    explicit Reader(const Bytes& b) : p_(b.data()), left_(b.size()) {}
    std::size_t remaining() const { return left_; }

    bool u8(std::uint8_t& v) {
        if (left_ < 1) return false;
        v = *p_++;
        --left_;
        return true;
    }
    bool u32(std::uint32_t& v) {
        if (left_ < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p_[i]) << (8 * i);
        p_ += 4;
        left_ -= 4;
        return true;
    }
    bool u64(std::uint64_t& v) {
        if (left_ < 8) return false;
        v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p_[i]) << (8 * i);
        p_ += 8;
        left_ -= 8;
        return true;
    }
    bool f64(double& d) {
        std::uint64_t u;
        if (!u64(u)) return false;
        std::memcpy(&d, &u, sizeof d);
        return true;
    }
    bool str(std::string& s, std::size_t n) {
        if (left_ < n) return false;
        s.assign(reinterpret_cast<const char*>(p_), n);
        p_ += n;
        left_ -= n;
        return true;
    }

private:
    const std::uint8_t* p_;
    std::size_t left_;
};

bool valid_type(std::uint32_t t) { return t >= 1 && t <= 6; }

}  



bool write_full(int fd, const void* buf, std::size_t n) {
    const auto* p = static_cast<const std::uint8_t*>(buf);
    while (n > 0) {
        ssize_t w = ::write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue; 
            return false;             
        }
        if (w == 0) {               
            errno = EIO;
            return false;
        }
        p += w;                       
        n -= static_cast<std::size_t>(w);
    }
    return true;
}

IoStatus read_full(int fd, void* buf, std::size_t n) {
    auto* p = static_cast<std::uint8_t*>(buf);
    std::size_t got = 0;
    while (got < n) {
        ssize_t r = ::read(fd, p + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return IoStatus::Error;
        }
        if (r == 0)  // EOF
            return got == 0 ? IoStatus::Eof : IoStatus::Truncated;
        got += static_cast<std::size_t>(r);  
    }
    return IoStatus::Ok;
}



bool send_message(int fd, MsgType type, const Bytes& payload) {
    if (payload.size() > kMaxPayload) {
        errno = EMSGSIZE;
        return false;
    }
    Bytes header;
    header.reserve(kHeaderSize);
    put_u32(header, static_cast<std::uint32_t>(type));
    put_u64(header, static_cast<std::uint64_t>(payload.size()));
    return write_full(fd, header.data(), header.size()) &&
           write_full(fd, payload.data(), payload.size());
}

IoStatus recv_message(int fd, MsgType& type, Bytes& payload) {
    std::uint8_t h[kHeaderSize];
    IoStatus st = read_full(fd, h, sizeof h);
    if (st != IoStatus::Ok) return st;  

    Bytes hb(h, h + sizeof h);
    Reader r(hb);
    std::uint32_t t = 0;
    std::uint64_t len = 0;
    r.u32(t);
    r.u64(len);
    if (!valid_type(t) || len > kMaxPayload) return IoStatus::BadMessage;

    payload.assign(static_cast<std::size_t>(len), 0);
    st = read_full(fd, payload.data(), payload.size());
    if (st == IoStatus::Eof) return IoStatus::Truncated; 
    if (st != IoStatus::Ok) return st;
    type = static_cast<MsgType>(t);
    return IoStatus::Ok;
}



Bytes encode_path(const std::string& path) {
    Bytes b;
    put_u32(b, static_cast<std::uint32_t>(path.size()));
    b.insert(b.end(), path.begin(), path.end());
    return b;
}

bool decode_path(const Bytes& b, std::string& path) {
    Reader r(b);
    std::uint32_t len;
    if (!r.u32(len) || len == 0 || len != r.remaining()) return false;
    return r.str(path, len);
}


Bytes encode_array(const ArrayMsg& m) {
    Bytes b;
    b.reserve(16 + m.values.size() * 9);
    put_u64(b, m.sequence);
    put_u64(b, m.values.size());
    for (double v : m.values) put_f64(b, v);
    for (std::uint8_t x : m.mask) b.push_back(x);
    return b;
}

bool decode_array(const Bytes& b, ArrayMsg& m) {
    Reader r(b);
    std::uint64_t n;
    if (!r.u64(m.sequence) || !r.u64(n)) return false;
    // قبل از resize چک می‌کنیم تا طول خراب باعث تخصیص عظیم نشود
    if (n == 0 || n > kMaxSamples || r.remaining() != n * 9) return false;
    m.values.resize(n);
    m.mask.resize(n);
    for (auto& v : m.values)
        if (!r.f64(v)) return false;
    for (auto& x : m.mask)
        if (!r.u8(x) || x > 1) return false;
    return true;
}


Bytes encode_worker_result(const WorkerResultMsg& m) {
    Bytes b;
    b.reserve(16 + m.values.size() * 8);
    put_u64(b, m.window_id);
    put_u64(b, m.values.size());
    for (double v : m.values) put_f64(b, v);
    return b;
}

bool decode_worker_result(const Bytes& b, WorkerResultMsg& m) {
    Reader r(b);
    std::uint64_t cnt;
    if (!r.u64(m.window_id) || !r.u64(cnt)) return false;
    if (cnt > kMaxSamples || r.remaining() != cnt * 8) return false;
    m.values.resize(cnt);
    for (auto& v : m.values)
        if (!r.f64(v)) return false;
    return true;
}


Bytes encode_row_result(const RowResultMsg& m) {
    Bytes b;
    put_u64(b, m.sequence);
    put_u64(b, m.chunks.size());
    for (std::size_t i = 0; i < m.chunks.size(); ++i) {
        put_u64(b, i);
        put_u64(b, m.chunks[i].size());
        for (double v : m.chunks[i]) put_f64(b, v);
    }
    return b;
}

bool decode_row_result(const Bytes& b, RowResultMsg& m) {
    Reader r(b);
    std::uint64_t k;
    if (!r.u64(m.sequence) || !r.u64(k)) return false;
    if (k > r.remaining() / 16) return false;  
    m.chunks.clear();
    m.chunks.reserve(k);
    for (std::uint64_t i = 0; i < k; ++i) {
        std::uint64_t id, cnt;
        if (!r.u64(id) || !r.u64(cnt)) return false;
        if (id != i || cnt > kMaxSamples || r.remaining() < cnt * 8) return false;
        std::vector<double> v(cnt);
        for (auto& x : v)
            if (!r.f64(x)) return false;
        m.chunks.push_back(std::move(v));
    }
    return r.remaining() == 0;
}


Bytes encode_done(std::uint64_t total_rows) {
    Bytes b;
    put_u64(b, total_rows);
    return b;
}

bool decode_done(const Bytes& b, std::uint64_t& total_rows) {
    Reader r(b);
    return r.u64(total_rows) && r.remaining() == 0;
}

Bytes encode_error(const ErrorMsg& m) {
    Bytes b;
    put_u32(b, m.code);
    put_u32(b, static_cast<std::uint32_t>(m.text.size()));
    b.insert(b.end(), m.text.begin(), m.text.end());
    return b;
}

bool decode_error(const Bytes& b, ErrorMsg& m) {
    Reader r(b);
    std::uint32_t len;
    if (!r.u32(m.code) || !r.u32(len) || len != r.remaining()) return false;
    return r.str(m.text, len);
}