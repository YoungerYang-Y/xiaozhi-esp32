#include "home_local_log.h"

#include "sdkconfig.h"

#if CONFIG_HOME_LOCAL_LOGS

#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
#include "home_usb_cdc.h"
#else
#include <driver/usb_serial_jtag.h>
#include <driver/usb_serial_jtag_vfs.h>
#endif
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "home_local_log_store.h"

namespace {
constexpr char kTag[] = "HomeLocalLog";
constexpr size_t kQueueDepth = 32;
constexpr int64_t kExportTimeoutUs = 90 * 1000 * 1000;

struct Event {
    uint64_t boot;
    uint64_t monotonic_us;
    uint64_t interaction;
    int64_t unix_ms;
    char type[32];
    char source[24];
    char text[513];
};

class PartitionFlash : public home_log::Flash {
public:
    const esp_partition_t* partition = nullptr;
    bool Read(size_t offset, void* data, size_t size) override {
        return esp_partition_read(partition, offset, data, size) == ESP_OK;
    }
    bool Write(size_t offset, const void* data, size_t size) override {
        return esp_partition_write(partition, offset, data, size) == ESP_OK;
    }
    bool Erase(size_t offset, size_t size) override {
        return esp_partition_erase_range(partition, offset, size) == ESP_OK;
    }
};

enum class SnapshotState { Idle, Requested, Capturing, Ready, Failed };
struct Runtime {
    QueueHandle_t queue = nullptr;
    PartitionFlash flash;
    std::atomic<bool> started{false}, ready{false}, time_reliable{false};
    std::atomic<uint32_t> dropped{0}, truncated{0}, failures{0}, tails{0}, invalid{0}, exports_failed{0};
    std::atomic<SnapshotState> snapshot_state{SnapshotState::Idle};
    // Only the USB task allocates/frees this buffer. Release/acquire state
    // transitions transfer ownership to/from the flash worker during capture.
    char* snapshot = nullptr;
    size_t snapshot_size = 0;
    uint64_t boot = 0;
};
Runtime runtime;

bool Identifier(const char* input, char* output, size_t capacity) {
    if (!input || !*input) {
        return false;
    }
    size_t i = 0;
    for (; i < capacity && input[i]; ++i) {
        unsigned char c = input[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.' || c == ':')) {
            return false;
        }
        output[i] = c;
    }
    if (i == capacity) {
        return false;
    }
    output[i] = 0;
    return true;
}

// Valid UTF-8 prefix; malformed bytes become U+FFFD, never an invalid JSON file.
bool CopyText(std::string_view input, char* output, size_t capacity) {
    size_t in = 0, out = 0;
    while (in < input.size()) {
        unsigned char c = input[in];
        size_t width = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 :
                       c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        bool valid = width && width <= input.size() - in;
        for (size_t j = 1; valid && j < width; ++j) {
            valid = (static_cast<unsigned char>(input[in + j]) & 0xc0) == 0x80;
        }
        if (valid && width >= 3) {
            unsigned char second = input[in + 1];
            valid = !(c == 0xe0 && second < 0xa0) && !(c == 0xed && second >= 0xa0) &&
                    !(c == 0xf0 && second < 0x90) && !(c == 0xf4 && second >= 0x90);
        }
        const size_t needed = valid ? width : 3;
        if (needed > capacity - 1 - out) {
            break;
        }
        if (valid) {
            // Embedded NUL is replaced so event.text always has a bounded terminator.
            if (c == 0) {
                output[out++] = '?';
            } else {
                memcpy(output + out, input.data() + in, width);
                out += width;
            }
            in += width;
        } else {
            memcpy(output + out, "\xef\xbf\xbd", 3);
            out += 3;
            ++in;
        }
    }
    output[out] = 0;
    return in != input.size();
}

size_t Encode(const Event& event, char* output) {
    char date[32] = "null";
    if (event.unix_ms > 0) {
        snprintf(date, sizeof(date), "%" PRId64, event.unix_ms);
    }
    size_t used = snprintf(output, home_log::Store::kMaxRecord,
                           "{\"boot\":\"%016" PRIx64 "\",\"monotonic_us\":%" PRIu64
                           ",\"unix_ms\":%s,\"interaction\":%" PRIu64
                           ",\"source\":\"%s\",\"type\":\"%s\",\"text\":\"",
                           event.boot, event.monotonic_us, date, event.interaction,
                           event.source, event.type);
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(event.text); *p; ++p) {
        if (*p < 0x20) {
            used += snprintf(output + used, 7, "\\u%04x", *p);
        } else {
            if (*p == '"' || *p == '\\') {
                output[used++] = '\\';
            }
            output[used++] = *p;
        }
    }
    output[used++] = '"';
    output[used++] = '}';
    return used;
}

void StorageTask(void*) {
    // Singleton worker owns these fixed buffers for its lifetime. Keep large
    // recovery/encoding buffers out of the task stack and its frame limit.
    static home_log::Store store(runtime.flash);
    if (!store.Open()) {
        ++runtime.failures;
        ESP_LOGE(kTag, "logs recovery failed; media preserved, recording disabled");
        // Keep consuming the bounded queue to report drops without accumulating.
    } else {
        runtime.ready = true;
        runtime.tails = store.RecoveredTails();
        runtime.invalid = store.InvalidSegments();
        char evidence[96];
        snprintf(evidence, sizeof(evidence), "tails=%" PRIu32 " invalid_segments=%" PRIu32,
                 runtime.tails.load(), runtime.invalid.load());
        HomeLocalLog::GetInstance().Record("log_recovery", "logger", 0, evidence);
    }
    static char json[home_log::Store::kMaxRecord];
    uint32_t reported_drops = 0, reported_failures = 0, reported_truncated = 0, reported_exports = 0;
    for (;;) {
        Event event;
        if (xQueueReceive(runtime.queue, &event, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (!runtime.ready || !store.Append({json, Encode(event, json)})) {
                ++runtime.dropped;
                if (runtime.ready) {
                    ++runtime.failures;
                }
            }
        }
        if (runtime.ready && (reported_drops != runtime.dropped || reported_failures != runtime.failures ||
                              reported_truncated != runtime.truncated || reported_exports != runtime.exports_failed)) {
            reported_drops = runtime.dropped;
            reported_failures = runtime.failures;
            reported_truncated = runtime.truncated;
            reported_exports = runtime.exports_failed;
            const size_t length = snprintf(json, sizeof(json),
                "{\"boot\":\"%016" PRIx64 "\",\"monotonic_us\":%" PRId64
                ",\"unix_ms\":null,\"interaction\":0,\"source\":\"logger\",\"type\":\"log_gaps\","
                "\"dropped\":%" PRIu32 ",\"write_failures\":%" PRIu32
                ",\"truncated\":%" PRIu32 ",\"export_failures\":%" PRIu32 "}",
                runtime.boot, esp_timer_get_time(), reported_drops, reported_failures,
                reported_truncated, reported_exports);
            // A failing medium must not produce an unbounded stream of diagnostics.
            store.Append({json, length});
        }
        SnapshotState expected = SnapshotState::Requested;
        if (runtime.snapshot_state.compare_exchange_strong(expected, SnapshotState::Capturing)) {
            bool ok = runtime.ready && store.Snapshot(runtime.snapshot, home_log::Store::kCapacity,
                                                     runtime.snapshot_size);
            runtime.snapshot_state = ok ? SnapshotState::Ready : SnapshotState::Failed;
        }
    }
}

bool Send(const char* data, size_t size, int64_t deadline) {
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    return HomeUsbCdc::GetInstance().WriteAll(data, size, deadline);
#else
    while (size && esp_timer_get_time() < deadline) {
        int sent = usb_serial_jtag_write_bytes(data, size, pdMS_TO_TICKS(20));
        if (sent > 0) {
            data += sent;
            size -= sent;
        } else {
            vTaskDelay(1);
        }
    }
    return size == 0;
#endif
}

bool Export() {
    const int64_t deadline = esp_timer_get_time() + kExportTimeoutUs;
    // HOME has PSRAM. Export fails explicitly if a full independent snapshot
    // cannot be allocated; it never pins old segments or waits for the host.
    runtime.snapshot = static_cast<char*>(heap_caps_malloc(home_log::Store::kCapacity,
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!runtime.snapshot) {
        return false;
    }
    runtime.snapshot_state = SnapshotState::Requested;
    bool expired = false;
    for (;;) {
        auto state = runtime.snapshot_state.load();
        if (state == SnapshotState::Ready || state == SnapshotState::Failed || state == SnapshotState::Idle) {
            break;
        }
        if (esp_timer_get_time() >= deadline) {
            expired = true;
            SnapshotState expected = SnapshotState::Requested;
            if (runtime.snapshot_state.compare_exchange_strong(expected, SnapshotState::Idle)) {
                break;
            }
            // Capturing owns the buffer. Never free memory under a flash read.
            // IDF partition reads are synchronous; no serial wait is involved.
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    bool ok = !expired && runtime.snapshot_state == SnapshotState::Ready;
    const uint32_t id = esp_random();
    const size_t length = runtime.snapshot_size;
    const uint32_t crc = ok ? home_log::Crc32(runtime.snapshot, length) : 0;
    char line[384];
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    HomeUsbCdc::ConsolePauseGuard pause_console;
#endif
    if (ok) {
        int size = snprintf(line, sizeof(line),
            "\n@HOMELOG BEGIN %08" PRIx32 " %u %08" PRIx32 " %" PRIu32 " %" PRIu32
            " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 "\n",
            id, unsigned(length), crc, runtime.dropped.load(), runtime.failures.load(),
            runtime.truncated.load(), runtime.tails.load(), runtime.invalid.load(),
            runtime.exports_failed.load());
        ok = Send(line, size, deadline);
    }
    // Frames fit the IDF console's default 256-byte TX buffer as well as our
    // larger buffer. A complete frame is one driver write, avoiding byte mixing.
    for (size_t offset = 0; ok && offset < length; offset += 64) {
        size_t part = std::min(size_t(64), length - offset);
        const char* bytes = runtime.snapshot + offset;
        int size = snprintf(line, sizeof(line), "@HOMELOG DATA %08" PRIx32 " %u %u %08" PRIx32 " ",
                            id, unsigned(offset), unsigned(part), home_log::Crc32(bytes, part));
        constexpr char hex[] = "0123456789abcdef";
        for (size_t j = 0; j < part; ++j) {
            unsigned char value = bytes[j];
            line[size++] = hex[value >> 4];
            line[size++] = hex[value & 15];
        }
        line[size++] = '\n';
        ok = Send(line, size, deadline);
    }
    if (ok) {
        int size = snprintf(line, sizeof(line), "@HOMELOG END %08" PRIx32 " %u %08" PRIx32 "\n",
                            id, unsigned(length), crc);
        ok = Send(line, size, deadline);
    }
    runtime.snapshot_state = SnapshotState::Idle;
    heap_caps_free(runtime.snapshot);
    runtime.snapshot = nullptr;
    return ok;
}

void UsbTask(void*) {
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    if (!HomeUsbCdc::GetInstance().Prepare()) {
        ++runtime.exports_failed;
        ESP_LOGE(kTag, "TinyUSB CDC transport unavailable");
        vTaskDelete(nullptr);
        return;
    }
#else
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t config = {.tx_buffer_size = 2048, .rx_buffer_size = 256};
        if (usb_serial_jtag_driver_install(&config) != ESP_OK) {
            ++runtime.exports_failed;
            ESP_LOGE(kTag, "USB Serial/JTAG driver unavailable");
            vTaskDelete(nullptr);
            return;
        }
    }
    // Secondary USB console otherwise bypasses the driver and writes directly
    // into the FIFO. Share its thread-safe TX ring with all normal ESP_LOG output.
    usb_serial_jtag_vfs_use_driver();
#endif
    char command[32];
    size_t used = 0;
    bool overflow = false;
    for (;;) {
        char byte;
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
        if (HomeUsbCdc::GetInstance().ReadBytes(&byte, 1, pdMS_TO_TICKS(100)) != 1) {
            continue;
        }
#else
        if (usb_serial_jtag_read_bytes(&byte, 1, pdMS_TO_TICKS(100)) != 1) {
            continue;
        }
#endif
        if (byte == '\n' || byte == '\r') {
            command[used] = 0;
            if (!overflow && strcmp(command, "HOMELOG EXPORT") == 0 && !Export()) {
                ++runtime.exports_failed;
                constexpr char error[] = "\n@HOMELOG ERROR snapshot_or_transport_failed\n";
                Send(error, sizeof(error) - 1, esp_timer_get_time() + 100000);
            }
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
            else if (!overflow && strcmp(command, "HOMELOG BOOTLOADER") == 0) {
                constexpr char ack[] = "\n@HOMELOG BOOTLOADER OK\n";
                Send(ack, sizeof(ack) - 1, esp_timer_get_time() + 200000);
                HomeUsbCdc::GetInstance().RequestDownloadBoot();
            }
#endif
            used = 0;
            overflow = false;
        } else if (used + 1 < sizeof(command) && !overflow) {
            command[used++] = byte;
        } else {
            overflow = true;
        }
    }
}
}  // namespace

HomeLocalLog& HomeLocalLog::GetInstance() {
    static HomeLocalLog instance;
    return instance;
}

bool HomeLocalLog::Start() {
    if (runtime.started) {
        return true;
    }
    runtime.flash.partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                      esp_partition_subtype_t(0x40), "logs");
    if (!runtime.flash.partition || runtime.flash.partition->size != home_log::Store::kCapacity ||
        runtime.flash.partition->address != 0xf00000 ||
        runtime.flash.partition->encrypted) {
        ESP_LOGE(kTag, "logs requires unencrypted data/0x40 partition of exactly 1MiB");
        return false;
    }
    runtime.boot = uint64_t(esp_random()) << 32 | esp_random();
    runtime.queue = xQueueCreate(kQueueDepth, sizeof(Event));
    if (!runtime.queue) {
        return false;
    }
    runtime.started = true;
    if (xTaskCreate(StorageTask, "home_log", 12288, nullptr, 1, nullptr) != pdPASS) {
        runtime.started = false;
        vQueueDelete(runtime.queue);
        runtime.queue = nullptr;
        return false;
    }
    if (xTaskCreate(UsbTask, "home_log_usb", 4096, nullptr, 1, nullptr) != pdPASS) {
        ++runtime.exports_failed;
        ESP_LOGE(kTag, "USB export task unavailable");
    }
    return true;
}

bool HomeLocalLog::Record(const char* type, const char* source, uint64_t interaction,
                          std::string_view text) {
    Event event{};
    if (!runtime.started || !Identifier(type, event.type, sizeof(event.type)) ||
        !Identifier(source, event.source, sizeof(event.source))) {
        ++runtime.dropped;
        return false;
    }
    event.boot = runtime.boot;
    event.monotonic_us = esp_timer_get_time();
    event.interaction = interaction;
    event.unix_ms = runtime.time_reliable ? int64_t(time(nullptr)) * 1000 : 0;
    if (CopyText(text, event.text, sizeof(event.text))) {
        ++runtime.truncated;
    }
    if (xQueueSend(runtime.queue, &event, 0) != pdTRUE) {
        ++runtime.dropped;
        return false;
    }
    return true;
}

void HomeLocalLog::SetTimeReliable(bool reliable) {
    runtime.time_reliable = reliable;
}

HomeLocalLog::Stats HomeLocalLog::GetStats() const {
    return {runtime.dropped, runtime.truncated, runtime.failures, runtime.tails, runtime.invalid,
            runtime.exports_failed, runtime.ready};
}

#else

HomeLocalLog& HomeLocalLog::GetInstance() {
    static HomeLocalLog instance;
    return instance;
}
bool HomeLocalLog::Start() { return false; }
bool HomeLocalLog::Record(const char*, const char*, uint64_t, std::string_view) { return false; }
void HomeLocalLog::SetTimeReliable(bool) {}
HomeLocalLog::Stats HomeLocalLog::GetStats() const { return {}; }

#endif
