#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace home_log {

// All offsets are relative to the dedicated logs partition. Only the worker
// accesses this interface; producers and the USB task never touch flash.
class Flash {
public:
    virtual ~Flash() = default;
    virtual bool Read(size_t offset, void* data, size_t size) = 0;
    virtual bool Write(size_t offset, const void* data, size_t size) = 0;
    virtual bool Erase(size_t offset, size_t size) = 0;
};

uint32_t Crc32(const void* data, size_t size, uint32_t previous = 0);

class Store {
public:
    static constexpr size_t kCapacity = 1024 * 1024;
    static constexpr size_t kSegmentSize = 64 * 1024;
    static constexpr size_t kSegments = kCapacity / kSegmentSize;
    static constexpr size_t kMaxRecord = 4096;
    static constexpr size_t kSegmentHeader = 32;
    static constexpr size_t kRecordHeader = 12;

    explicit Store(Flash& flash) : flash_(flash) {}
    // Recovery reads only. Unknown nonempty media without a valid segment is
    // rejected, never implicitly formatted. Bad tails seal the affected segment.
    bool Open();
    bool Append(std::string_view json);
    // Called between appends by the same worker. Copies complete JSONL records
    // in sequence order; the caller then owns a snapshot independent of rotation.
    bool Snapshot(char* output, size_t capacity, size_t& size);
    uint32_t RecoveredTails() const { return recovered_tails_; }
    uint32_t InvalidSegments() const { return invalid_segments_; }

private:
    struct Segment {
        uint64_t sequence = 0;
        size_t used = kSegmentHeader;
        bool valid = false;
        bool sealed = false;
    };
    // Reused by recovery; do not put a 4KiB record on the ESP task stack.
    std::array<uint8_t, kMaxRecord> scratch_{};
    Flash& flash_;
    std::array<Segment, kSegments> segments_{};
    int current_ = -1;
    uint64_t sequence_ = 0;
    uint32_t recovered_tails_ = 0;
    uint32_t invalid_segments_ = 0;
    bool open_ = false;

    bool Rotate();
    bool Erased(size_t offset, size_t size, bool& erased);
};

}  // namespace home_log
