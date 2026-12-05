#pragma once

// TODO: Declare your own IPC message types and transfer functions here.
// The communication protocol is part of the assignment.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

using Bytes = std::vector<std::uint8_t>;

enum class MsgType : std::uint32_t {
    Path = 1,          // main -> Stage1
    Array = 2,         // Stage1 -> Stage2 -> Stage3
    WorkerResult = 3,  // worker -> Stage3
    RowResult = 4,     // Stage3 -> main
    Done = 5,         
    Error = 6          
};

enum class IoStatus {
    Ok,    
    Eof,        
    Truncated, 
    BadMessage,
    Error    
};

constexpr std::size_t kHeaderSize = 12;
constexpr std::uint64_t kMaxPayload = 16ull * 1024 * 1024; 
constexpr std::size_t kMaxSamples = 100000;

// ---- لایه‌ی پایین: انتقال کامل بایت‌ها ----
bool write_full(int fd, const void* buf, std::size_t n); 
IoStatus read_full(int fd, void* buf, std::size_t n);

// ---- لایه‌ی پیام ----
bool send_message(int fd, MsgType type, const Bytes& payload);
IoStatus recv_message(int fd, MsgType& type, Bytes& payload);

// ---- محتوای منطقی پیام‌ها ----
struct ArrayMsg {
    std::uint64_t sequence = 0;
    std::vector<double> values;
    std::vector<std::uint8_t> mask; 
};

struct WorkerResultMsg {
    std::uint64_t window_id = 0;
    std::vector<double> values;
};

struct RowResultMsg {
    std::uint64_t sequence = 0;
    std::vector<std::vector<double>> chunks; 
};

struct ErrorMsg {
    std::uint32_t code = 0;
    std::string text;
};

Bytes encode_path(const std::string& path);
bool decode_path(const Bytes& b, std::string& path);

Bytes encode_array(const ArrayMsg& m);
bool decode_array(const Bytes& b, ArrayMsg& m);

Bytes encode_worker_result(const WorkerResultMsg& m);
bool decode_worker_result(const Bytes& b, WorkerResultMsg& m);

Bytes encode_row_result(const RowResultMsg& m);
bool decode_row_result(const Bytes& b, RowResultMsg& m);

Bytes encode_done(std::uint64_t total_rows);
bool decode_done(const Bytes& b, std::uint64_t& total_rows);

Bytes encode_error(const ErrorMsg& m);
bool decode_error(const Bytes& b, ErrorMsg& m);