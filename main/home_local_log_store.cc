#include "home_local_log_store.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace home_log {
namespace {
constexpr uint32_t kSegmentMagic = 0x31474c48;  // HLG1, little endian
constexpr uint32_t kRecordMagic = 0x31524c48;   // HLR1

uint32_t Get32(const uint8_t* data) {
    return uint32_t(data[0]) | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 |
           uint32_t(data[3]) << 24;
}
void Put32(uint8_t* data, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        data[i] = value >> (8 * i);
    }
}
uint64_t Get64(const uint8_t* data) {
    return Get32(data) | uint64_t(Get32(data + 4)) << 32;
}
void Put64(uint8_t* data, uint64_t value) {
    Put32(data, value);
    Put32(data + 4, value >> 32);
}
bool AllErased(const uint8_t* data, size_t size) {
    return std::all_of(data, data + size, [](uint8_t value) { return value == 0xff; });
}
size_t RecordSize(size_t size) {
    return (Store::kRecordHeader + size + 3) & ~size_t(3);
}
}  // namespace

uint32_t Crc32(const void* data, size_t size, uint32_t previous) {
    auto bytes = static_cast<const uint8_t*>(data);
    uint32_t crc = ~previous;
    for (size_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
        }
    }
    return ~crc;
}

bool Store::Erased(size_t offset, size_t size, bool& erased) {
    uint8_t buffer[256];
    erased = true;
    while (size) {
        size_t part = std::min(size, sizeof(buffer));
        if (!flash_.Read(offset, buffer, part)) {
            return false;
        }
        if (!AllErased(buffer, part)) {
            erased = false;
            return true;
        }
        size -= part;
        offset += part;
    }
    return true;
}

bool Store::Open() {
    open_ = false;
    current_ = -1;
    sequence_ = 0;
    recovered_tails_ = invalid_segments_ = 0;
    segments_ = {};
    auto* payload = scratch_.data();
    bool nonempty = false;
    for (size_t i = 0; i < kSegments; ++i) {
        auto& segment = segments_[i];
        const size_t base = i * kSegmentSize;
        uint8_t header[kSegmentHeader];
        if (!flash_.Read(base, header, sizeof(header))) {
            return false;
        }
        if (AllErased(header, sizeof(header))) {
            bool erased;
            if (!Erased(base + sizeof(header), kSegmentSize - sizeof(header), erased)) {
                return false;
            }
            if (!erased) {
                nonempty = true;
                ++invalid_segments_;
            }
            continue;
        }
        nonempty = true;
        if (Get32(header) != kSegmentMagic || Get32(header + 28) != Crc32(header, 28) ||
            Get64(header + 8) == 0) {
            ++invalid_segments_;
            continue;
        }
        // Version is meaningful only after the entire header is committed.
        // A torn version field is corrupt media, not evidence of a newer format.
        if (Get32(header + 4) != 1) {
            return false;
        }
        segment.valid = true;
        segment.sequence = Get64(header + 8);
        for (size_t j = 0; j < i; ++j) {
            if (segments_[j].valid && segments_[j].sequence == segment.sequence) {
                return false;
            }
        }
        if (segment.sequence > sequence_) {
            sequence_ = segment.sequence;
            current_ = i;
        }
        while (segment.used + kRecordHeader <= kSegmentSize) {
            uint8_t record[kRecordHeader];
            if (!flash_.Read(base + segment.used, record, sizeof(record))) {
                return false;
            }
            if (AllErased(record, sizeof(record))) {
                // Payload is written before its commit header. An erased header
                // alone cannot prove the tail is safe to program after a reboot.
                bool erased;
                if (!Erased(base + segment.used, kSegmentSize - segment.used, erased)) {
                    return false;
                }
                segment.sealed = !erased;
                break;
            }
            const size_t length = Get32(record + 4);
            if (Get32(record) != kRecordMagic || length == 0 || length > kMaxRecord ||
                RecordSize(length) > kSegmentSize - segment.used) {
                segment.sealed = true;
                break;
            }
            if (!flash_.Read(base + segment.used + kRecordHeader, payload, length)) {
                return false;
            }
            if (Get32(record + 8) != Crc32(payload, length)) {
                segment.sealed = true;
                break;
            }
            segment.used += RecordSize(length);
        }
        if (segment.sealed) {
            ++recovered_tails_;
        }
    }
    open_ = current_ >= 0 || !nonempty;
    return open_;
}

bool Store::Rotate() {
    if (sequence_ == std::numeric_limits<uint64_t>::max()) {
        return false;
    }
    const size_t next = current_ < 0 ? 0 : (current_ + 1) % kSegments;
    // The complete oldest segment is the only erase unit. A failed erase may
    // destroy it partially, so exclude it from subsequent snapshots immediately.
    segments_[next] = {};
    if (!flash_.Erase(next * kSegmentSize, kSegmentSize)) {
        return false;
    }
    uint8_t header[kSegmentHeader] = {};
    Put32(header, kSegmentMagic);
    Put32(header + 4, 1);
    Put64(header + 8, sequence_ + 1);
    Put32(header + 28, Crc32(header, 28));
    if (!flash_.Write(next * kSegmentSize, header, sizeof(header))) {
        return false;
    }
    current_ = next;
    auto& segment = segments_[next];
    segment.sequence = ++sequence_;
    segment.valid = true;
    return true;
}

bool Store::Append(std::string_view json) {
    if (!open_ || json.empty() || json.size() > kMaxRecord ||
        json.find('\n') != std::string_view::npos) {
        return false;
    }
    if (current_ < 0 || segments_[current_].sealed ||
        RecordSize(json.size()) > kSegmentSize - segments_[current_].used) {
        if (!Rotate()) {
            return false;
        }
    }
    auto& segment = segments_[current_];
    const size_t offset = current_ * kSegmentSize + segment.used;
    uint8_t record[kRecordHeader];
    Put32(record, kRecordMagic);
    Put32(record + 4, json.size());
    Put32(record + 8, Crc32(json.data(), json.size()));
    if (!flash_.Write(offset + kRecordHeader, json.data(), json.size()) ||
        !flash_.Write(offset, record, sizeof(record))) {
        segment.sealed = true;
        return false;
    }
    segment.used += RecordSize(json.size());
    return true;
}

bool Store::Snapshot(char* output, size_t capacity, size_t& size) {
    size = 0;
    if (!open_ || !output) {
        return false;
    }
    std::array<size_t, kSegments> order;
    for (size_t i = 0; i < kSegments; ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [this](size_t a, size_t b) {
        return segments_[a].sequence < segments_[b].sequence;
    });
    for (size_t index : order) {
        const auto& segment = segments_[index];
        if (!segment.valid) {
            continue;
        }
        for (size_t position = kSegmentHeader; position < segment.used;) {
            uint8_t record[kRecordHeader];
            if (!flash_.Read(index * kSegmentSize + position, record, sizeof(record))) {
                size = 0;
                return false;
            }
            const size_t length = Get32(record + 4);
            if (Get32(record) != kRecordMagic || !length || length > kMaxRecord ||
                RecordSize(length) > segment.used - position || size > capacity ||
                length + 1 > capacity - size ||
                !flash_.Read(index * kSegmentSize + position + kRecordHeader, output + size, length) ||
                Get32(record + 8) != Crc32(output + size, length)) {
                size = 0;
                return false;
            }
            size += length;
            output[size++] = '\n';
            position += RecordSize(length);
        }
    }
    return true;
}

}  // namespace home_log
