#ifndef HOME_TF_USB_STORAGE_H_
#define HOME_TF_USB_STORAGE_H_

#include "sdkconfig.h"

#if defined(CONFIG_WAVESHARE_1_85C_HOME_USB_MSC) && CONFIG_WAVESHARE_1_85C_HOME_USB_MSC

#include <esp_io_expander.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>

#include "driver/sdmmc_host.h"
#include "home_tf_usb_policy.h"
#include "tinyusb.h"
#include "tinyusb_msc.h"

class HomeTfUsbStorage {
public:
    bool Start(esp_io_expander_handle_t io_expander);

    bool IsCardPresent() const { return card_present_.load(); }
    bool IsMountedToApp() const { return mounted_to_app_.load(); }
    bool IsExposedToUsb() const { return exposed_to_usb_.load(); }
    uint64_t CapacityMegabytes() const { return capacity_mb_.load(); }

private:
    static void TaskEntry(void* arg);
    static void OnTinyUsbEvent(tinyusb_event_t* event, void* arg);
    static void OnMscStorageEvent(tinyusb_msc_storage_handle_t handle, tinyusb_msc_event_t* event,
                                  void* arg);

    void Run();
    bool InitSdmmcCard();
    void ApplyDesiredOwner(HomeTfUsbPolicy::StorageOwner owner);
    void RecordStatus(const char* detail);
    void EnterRomDownloadBoot();

    esp_io_expander_handle_t io_expander_ = nullptr;
    TaskHandle_t task_ = nullptr;
    sdmmc_card_t* sd_card_ = nullptr;
    sdmmc_host_t sd_host_ = SDMMC_HOST_DEFAULT();
    bool sd_host_initialized_ = false;
    tinyusb_msc_storage_handle_t storage_hdl_ = nullptr;

    HomeTfUsbPolicy policy_;
    std::atomic<bool> card_present_{false};
    std::atomic<bool> mounted_to_app_{false};
    std::atomic<bool> exposed_to_usb_{false};
    std::atomic<uint64_t> capacity_mb_{0};
    std::atomic<bool> host_ejected_pending_{false};
    std::atomic<bool> download_boot_requested_{false};
    std::atomic<bool> self_changing_mount_{false};
    std::atomic<bool> format_required_seen_{false};
    bool reclaimed_on_suspend_ = false;
};

#endif  // CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
#endif  // HOME_TF_USB_STORAGE_H_
