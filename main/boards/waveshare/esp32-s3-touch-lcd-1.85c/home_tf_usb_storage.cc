#include "home_tf_usb_storage.h"

#if defined(CONFIG_WAVESHARE_1_85C_HOME_USB_MSC) && CONFIG_WAVESHARE_1_85C_HOME_USB_MSC

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <sdmmc_cmd.h>

#include <cinttypes>
#include <cstdio>

#include "config.h"
#include "esp_private/usb_phy.h"
#include "home_tf_player.h"
#include "home_usb_cdc.h"
#include "soc/rtc_cntl_reg.h"
#include "tinyusb_default_config.h"
#if CONFIG_HOME_LOCAL_LOGS
#include "home_local_log.h"
#endif

namespace {
constexpr char kTag[] = "HomeTfUsb";
constexpr uint32_t kPollIntervalMs = 250;
}  // namespace

bool HomeTfUsbStorage::Start(esp_io_expander_handle_t io_expander) {
    if (task_) {
        return true;
    }
    io_expander_ = io_expander;

    // Prepare the CDC RX stream buffer before HomeLocalLog::Start() spawns UsbTask.
    HomeUsbCdc::GetInstance().Prepare();

    // Drive TCA9554 P2 (Extend_IO3 / SD_D3) high so the TF card stays in SD native mode.
    if (io_expander_ != nullptr) {
        esp_err_t err =
            esp_io_expander_set_dir(io_expander_, IO_EXPANDER_PIN_NUM_2, IO_EXPANDER_OUTPUT);
        if (err == ESP_OK) {
            err = esp_io_expander_set_level(io_expander_, IO_EXPANDER_PIN_NUM_2, 1);
        }
        if (err != ESP_OK) {
            ESP_LOGW(kTag, "Failed to drive TCA9554 SD_D3 high: %s", esp_err_to_name(err));
        }
    }

    if (xTaskCreate(TaskEntry, "home_tf_usb", 6144, this, tskIDLE_PRIORITY + 2, &task_) != pdPASS) {
        task_ = nullptr;
        ESP_LOGE(kTag, "Failed to create home_tf_usb task");
        return false;
    }
    return true;
}

void HomeTfUsbStorage::TaskEntry(void* arg) {
    static_cast<HomeTfUsbStorage*>(arg)->Run();
    vTaskDelete(nullptr);
}

void HomeTfUsbStorage::OnTinyUsbEvent(tinyusb_event_t* event, void* arg) {
    auto* self = static_cast<HomeTfUsbStorage*>(arg);
    if (!self || !event) {
        return;
    }
    if (self->task_) {
        xTaskNotifyGive(self->task_);
    }
}

void HomeTfUsbStorage::OnMscStorageEvent(tinyusb_msc_storage_handle_t /*handle*/,
                                         tinyusb_msc_event_t* event, void* arg) {
    auto* self = static_cast<HomeTfUsbStorage*>(arg);
    if (!self || !event) {
        return;
    }
    switch (event->id) {
        case TINYUSB_MSC_EVENT_MOUNT_START:
            // tinyusb_msc.c emits MOUNT_START before updating storage->mount_point;
            // MOUNT_APP here means /sdcard is about to be unmounted for USB host access.
            if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) {
                HomeTfPlayer::GetInstance().OnBeforeStorageUnmount();
            }
            break;
        case TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
            if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) {
                self->mounted_to_app_.store(true);
                self->exposed_to_usb_.store(false);
                if (!self->self_changing_mount_.load() && tud_mounted() && !tud_suspended()) {
                    self->host_ejected_pending_.store(true);
                }
                HomeTfPlayer::GetInstance().OnStorageMountedLocal(HOME_TF_MOUNT_POINT);
            } else {
                self->mounted_to_app_.store(false);
                self->exposed_to_usb_.store(true);
                HomeTfPlayer::GetInstance().OnStorageUsbExposed();
            }
            if (self->task_) {
                xTaskNotifyGive(self->task_);
            }
            break;
        case TINYUSB_MSC_EVENT_FORMAT_REQUIRED:
            self->format_required_seen_.store(true);
            HomeTfPlayer::GetInstance().OnStorageAbsent();
            ESP_LOGW(kTag, "TF card local FatFS mount requires FAT32 (do_not_format preserved)");
            break;
        case TINYUSB_MSC_EVENT_MOUNT_FAILED:
        case TINYUSB_MSC_EVENT_FORMAT_FAILED:
            HomeTfPlayer::GetInstance().OnStorageAbsent();
            ESP_LOGW(kTag, "TF card mount/unmount operation reported failure");
            break;
        default:
            break;
    }
}

bool HomeTfUsbStorage::InitSdmmcCard() {
    // Allow SD_D3 pull-up and card power rail to settle before CMD0/CMD8.
    vTaskDelay(pdMS_TO_TICKS(20));

    sd_host_ = SDMMC_HOST_DEFAULT();
    sd_host_.max_freq_khz = SDMMC_FREQ_DEFAULT;  // 20 MHz 1-line SDMMC.

    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1;
    slot_config.clk = HOME_TF_SDMMC_CLK_GPIO;
    slot_config.cmd = HOME_TF_SDMMC_CMD_GPIO;
    slot_config.d0 = HOME_TF_SDMMC_D0_GPIO;
    slot_config.cd = SDMMC_SLOT_NO_CD;
    slot_config.wp = SDMMC_SLOT_NO_WP;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    // Allocate sdmmc_card_t in internal RAM so DMA transfers never touch PSRAM.
    sd_card_ = static_cast<sdmmc_card_t*>(
        heap_caps_calloc(1, sizeof(sdmmc_card_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!sd_card_) {
        ESP_LOGE(kTag, "Failed to allocate internal RAM for sdmmc_card_t");
        return false;
    }

    esp_err_t ret = (*sd_host_.init)();
    if (ret != ESP_OK) {
        ESP_LOGW(kTag, "sdmmc_host_init failed: %s", esp_err_to_name(ret));
        heap_caps_free(sd_card_);
        sd_card_ = nullptr;
        return false;
    }
    sd_host_initialized_ = true;

    ret = sdmmc_host_init_slot(sd_host_.slot, &slot_config);
    if (ret != ESP_OK) {
        ESP_LOGW(kTag, "sdmmc_host_init_slot failed: %s", esp_err_to_name(ret));
        goto cleanup;
    }

    ret = sdmmc_card_init(&sd_host_, sd_card_);
    if (ret != ESP_OK) {
        ESP_LOGW(kTag, "No TF card detected or init failed: %s", esp_err_to_name(ret));
        goto cleanup;
    }

    {
        const uint64_t bytes =
            static_cast<uint64_t>(sd_card_->csd.capacity) * sd_card_->csd.sector_size;
        capacity_mb_.store(bytes / (1024ULL * 1024ULL));
        ESP_LOGI(kTag, "TF card detected: name=%.5s capacity=%" PRIu64 " MB sector=%u",
                 sd_card_->cid.name, capacity_mb_.load(),
                 static_cast<unsigned>(sd_card_->csd.sector_size));
    }
    return true;

cleanup:
    if (sd_host_initialized_) {
        if (sd_host_.flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
            sd_host_.deinit_p(sd_host_.slot);
        } else {
            (*sd_host_.deinit)();
        }
        sd_host_initialized_ = false;
    }
    if (sd_card_) {
        heap_caps_free(sd_card_);
        sd_card_ = nullptr;
    }
    return false;
}

void HomeTfUsbStorage::ApplyDesiredOwner(HomeTfUsbPolicy::StorageOwner owner) {
    if (!storage_hdl_) {
        return;
    }
    tinyusb_msc_mount_point_t current = TINYUSB_MSC_STORAGE_MOUNT_USB;
    if (tinyusb_msc_get_storage_mount_point(storage_hdl_, &current) != ESP_OK) {
        return;
    }
    const tinyusb_msc_mount_point_t target = (owner == HomeTfUsbPolicy::StorageOwner::UsbHost)
                                                 ? TINYUSB_MSC_STORAGE_MOUNT_USB
                                                 : TINYUSB_MSC_STORAGE_MOUNT_APP;
    if (current == target) {
        mounted_to_app_.store(current == TINYUSB_MSC_STORAGE_MOUNT_APP);
        exposed_to_usb_.store(current == TINYUSB_MSC_STORAGE_MOUNT_USB);
        return;
    }
    self_changing_mount_.store(true);
    const esp_err_t err = tinyusb_msc_set_storage_mount_point(storage_hdl_, target);
    self_changing_mount_.store(false);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Failed switching TF mount point to %s: %s",
                 target == TINYUSB_MSC_STORAGE_MOUNT_USB ? "usb" : "app", esp_err_to_name(err));
        return;
    }
    mounted_to_app_.store(target == TINYUSB_MSC_STORAGE_MOUNT_APP);
    exposed_to_usb_.store(target == TINYUSB_MSC_STORAGE_MOUNT_USB);
}

void HomeTfUsbStorage::RecordStatus(const char* detail) {
#if CONFIG_HOME_LOCAL_LOGS
    if (HomeLocalLog::GetInstance().GetStats().ready) {
        HomeLocalLog::GetInstance().Record("tf_storage", "usb_msc", 0, detail);
    }
#else
    (void)detail;
#endif
}

void HomeTfUsbStorage::EnterRomDownloadBoot() {
    ESP_LOGI(kTag, "Entering ESP32-S3 ROM download mode via USB Serial/JTAG");
    vTaskDelay(pdMS_TO_TICKS(60));

    HomeUsbCdc::GetInstance().StopConsole();
    HomeTfPlayer::GetInstance().OnBeforeStorageUnmount();
    if (storage_hdl_) {
        tinyusb_msc_delete_storage(storage_hdl_);
        storage_hdl_ = nullptr;
    }
    tinyusb_driver_uninstall();

    // Re-bind internal USB PHY back to hardware USB-Serial/JTAG so esptool sees COM3 on reboot.
    usb_phy_handle_t jtag_phy = nullptr;
    usb_phy_config_t phy_conf = {};
    phy_conf.controller = USB_PHY_CTRL_SERIAL_JTAG;
    phy_conf.target = USB_PHY_TARGET_INT;
    if (usb_new_phy(&phy_conf, &jtag_phy) != ESP_OK) {
        ESP_LOGW(kTag, "Failed to re-bind USB PHY to Serial/JTAG before reboot");
    }

    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}

void HomeTfUsbStorage::Run() {
    const bool card_ok = InitSdmmcCard();
    if (card_ok) {
        tinyusb_msc_driver_config_t drv_cfg = {};
        drv_cfg.user_flags.auto_mount_off = 0;
        drv_cfg.callback = &OnMscStorageEvent;
        drv_cfg.callback_arg = this;
        esp_err_t err = tinyusb_msc_install_driver(&drv_cfg);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(kTag, "tinyusb_msc_install_driver failed: %s", esp_err_to_name(err));
        }

        tinyusb_msc_storage_config_t storage_cfg = {};
        storage_cfg.medium.card = sd_card_;
        storage_cfg.mount_point = TINYUSB_MSC_STORAGE_MOUNT_APP;
        storage_cfg.fat_fs.base_path = const_cast<char*>(HOME_TF_MOUNT_POINT);
        storage_cfg.fat_fs.config.max_files = 5;
        storage_cfg.fat_fs.config.format_if_mount_failed = false;
        storage_cfg.fat_fs.do_not_format = true;
        storage_cfg.fat_fs.format_flags = 0;

        err = tinyusb_msc_new_storage_sdmmc(&storage_cfg, &storage_hdl_);
        if (err == ESP_OK) {
            card_present_.store(true);
            if (format_required_seen_.load()) {
                mounted_to_app_.store(false);
                exposed_to_usb_.store(false);
                HomeTfPlayer::GetInstance().OnStorageAbsent();
            } else {
                mounted_to_app_.store(true);
                exposed_to_usb_.store(false);
            }
            policy_.OnCardInitialized(true);
            ESP_LOGI(kTag, "TF storage registered at %s (%" PRIu64 " MB)", HOME_TF_MOUNT_POINT,
                     capacity_mb_.load());
        } else {
            ESP_LOGW(kTag, "tinyusb_msc_new_storage_sdmmc failed: %s", esp_err_to_name(err));
            storage_hdl_ = nullptr;
            policy_.OnCardInitialized(false);
            HomeTfPlayer::GetInstance().OnStorageAbsent();
        }
    } else {
        policy_.OnCardInitialized(false);
        HomeTfPlayer::GetInstance().OnStorageAbsent();
    }

    // Always install TinyUSB + CDC even when no TF card is inserted so serial logs,
    // HOMELOG EXPORT, and software bootloader entry remain available.
    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(&OnTinyUsbEvent, this);
    esp_err_t usb_err = tinyusb_driver_install(&tusb_cfg);
    if (usb_err != ESP_OK) {
        ESP_LOGE(kTag, "tinyusb_driver_install failed: %s", esp_err_to_name(usb_err));
        return;
    }

    HomeUsbCdc::GetInstance().StartCdc([this]() {
        download_boot_requested_.store(true);
        if (task_) {
            xTaskNotifyGive(task_);
        }
    });

    ESP_LOGI(kTag, "TinyUSB composite MSC+CDC ready (card_present=%d)",
             static_cast<int>(card_present_.load()));

    bool initial_logged = false;
    auto last_logged_owner = HomeTfUsbPolicy::StorageOwner::None;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kPollIntervalMs));

        if (download_boot_requested_.load()) {
            EnterRomDownloadBoot();
        }

        if (host_ejected_pending_.exchange(false)) {
            policy_.OnHostEjected();
        }

        const bool mounted = tud_mounted();
        const bool suspended = tud_suspended();
        const int64_t now_us = esp_timer_get_time();
        policy_.OnUsbState(mounted, suspended, now_us);

        if (!mounted) {
            reclaimed_on_suspend_ = false;
        }

        const auto desired = policy_.desired_owner();
        auto actual_owner = HomeTfUsbPolicy::StorageOwner::None;
        if (card_present_.load() && storage_hdl_) {
            // Regular attach/detach/eject transitions are handled serially by esp_tinyusb's
            // own tusb_task (auto_mount_off=0). Only intervene here for self-powered cable
            // unplug without VBUS GPIO (sustained USB suspend >= 1.5s) and host resume.
            if (mounted && suspended && desired == HomeTfUsbPolicy::StorageOwner::App) {
                ApplyDesiredOwner(HomeTfUsbPolicy::StorageOwner::App);
                reclaimed_on_suspend_ = true;
            } else if (reclaimed_on_suspend_ && mounted && !suspended &&
                       desired == HomeTfUsbPolicy::StorageOwner::UsbHost) {
                ApplyDesiredOwner(HomeTfUsbPolicy::StorageOwner::UsbHost);
                reclaimed_on_suspend_ = false;
            }

            tinyusb_msc_mount_point_t actual_mp = TINYUSB_MSC_STORAGE_MOUNT_APP;
            if (tinyusb_msc_get_storage_mount_point(storage_hdl_, &actual_mp) == ESP_OK) {
                const bool is_usb = (actual_mp == TINYUSB_MSC_STORAGE_MOUNT_USB);
                mounted_to_app_.store(!is_usb);
                exposed_to_usb_.store(is_usb);
                actual_owner = is_usb ? HomeTfUsbPolicy::StorageOwner::UsbHost
                                      : HomeTfUsbPolicy::StorageOwner::App;
            }
        }

#if CONFIG_HOME_LOCAL_LOGS
        if (HomeLocalLog::GetInstance().GetStats().ready) {
            if (!initial_logged || actual_owner != last_logged_owner) {
                char detail[128];
                const char* owner_name =
                    actual_owner == HomeTfUsbPolicy::StorageOwner::UsbHost ? "usb"
                    : actual_owner == HomeTfUsbPolicy::StorageOwner::App   ? "app"
                                                                           : "none";
                snprintf(detail, sizeof(detail),
                         "present=%d mb=%" PRIu64 " owner=%s format_req=%d",
                         static_cast<int>(card_present_.load()), capacity_mb_.load(), owner_name,
                         static_cast<int>(format_required_seen_.load()));
                RecordStatus(detail);
                initial_logged = true;
                last_logged_owner = actual_owner;
            }
        }
#endif
    }
}

#endif  // CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
