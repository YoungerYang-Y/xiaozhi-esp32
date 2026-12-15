#include "application.h"
#include "button.h"
#include "codecs/box_audio_codec.h"
#include "codecs/no_audio_codec.h"
#include "config.h"
#include "display/lcd_display.h"
#include "system_reset.h"
#include "wifi_board.h"

#include <driver/i2c_master.h>
#include <driver/ledc.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_st77916.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "esp_io_expander_tca9554.h"
#include "i2c_device.h"

#if CONFIG_WAVESHARE_1_85C_HOME
#include <esp_lcd_touch_cst816s.h>
#include <freertos/task.h>

#include <atomic>

#include "home_battery_status.h"
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
#include "home_tf_usb_storage.h"
#endif
#if CONFIG_HOME_LOCAL_LOGS
#include "home_local_log.h"
#endif
#include "home_touch_gesture.h"
#endif

#define TAG "waveshare_lcd_1_85c"

#define LCD_OPCODE_WRITE_CMD (0x02ULL)
#define LCD_OPCODE_READ_CMD (0x0BULL)
#define LCD_OPCODE_WRITE_COLOR (0x32ULL)

static const st77916_lcd_init_cmd_t vendor_specific_init_new[] = {
    {0xF0, (uint8_t[]){0x28}, 1, 0},
    {0xF2, (uint8_t[]){0x28}, 1, 0},
    {0x73, (uint8_t[]){0xF0}, 1, 0},
    {0x7C, (uint8_t[]){0xD1}, 1, 0},
    {0x83, (uint8_t[]){0xE0}, 1, 0},
    {0x84, (uint8_t[]){0x61}, 1, 0},
    {0xF2, (uint8_t[]){0x82}, 1, 0},
    {0xF0, (uint8_t[]){0x00}, 1, 0},
    {0xF0, (uint8_t[]){0x01}, 1, 0},
    {0xF1, (uint8_t[]){0x01}, 1, 0},
    {0xB0, (uint8_t[]){0x56}, 1, 0},
    {0xB1, (uint8_t[]){0x4D}, 1, 0},
    {0xB2, (uint8_t[]){0x24}, 1, 0},
    {0xB4, (uint8_t[]){0x87}, 1, 0},
    {0xB5, (uint8_t[]){0x44}, 1, 0},
    {0xB6, (uint8_t[]){0x8B}, 1, 0},
    {0xB7, (uint8_t[]){0x40}, 1, 0},
    {0xB8, (uint8_t[]){0x86}, 1, 0},
    {0xBA, (uint8_t[]){0x00}, 1, 0},
    {0xBB, (uint8_t[]){0x08}, 1, 0},
    {0xBC, (uint8_t[]){0x08}, 1, 0},
    {0xBD, (uint8_t[]){0x00}, 1, 0},
    {0xC0, (uint8_t[]){0x80}, 1, 0},
    {0xC1, (uint8_t[]){0x10}, 1, 0},
    {0xC2, (uint8_t[]){0x37}, 1, 0},
    {0xC3, (uint8_t[]){0x80}, 1, 0},
    {0xC4, (uint8_t[]){0x10}, 1, 0},
    {0xC5, (uint8_t[]){0x37}, 1, 0},
    {0xC6, (uint8_t[]){0xA9}, 1, 0},
    {0xC7, (uint8_t[]){0x41}, 1, 0},
    {0xC8, (uint8_t[]){0x01}, 1, 0},
    {0xC9, (uint8_t[]){0xA9}, 1, 0},
    {0xCA, (uint8_t[]){0x41}, 1, 0},
    {0xCB, (uint8_t[]){0x01}, 1, 0},
    {0xD0, (uint8_t[]){0x91}, 1, 0},
    {0xD1, (uint8_t[]){0x68}, 1, 0},
    {0xD2, (uint8_t[]){0x68}, 1, 0},
    {0xF5, (uint8_t[]){0x00, 0xA5}, 2, 0},
    {0xDD, (uint8_t[]){0x4F}, 1, 0},
    {0xDE, (uint8_t[]){0x4F}, 1, 0},
    {0xF1, (uint8_t[]){0x10}, 1, 0},
    {0xF0, (uint8_t[]){0x00}, 1, 0},
    {0xF0, (uint8_t[]){0x02}, 1, 0},
    {0xE0,
     (uint8_t[]){0xF0, 0x0A, 0x10, 0x09, 0x09, 0x36, 0x35, 0x33, 0x4A, 0x29, 0x15, 0x15, 0x2E,
                 0x34},
     14, 0},
    {0xE1,
     (uint8_t[]){0xF0, 0x0A, 0x0F, 0x08, 0x08, 0x05, 0x34, 0x33, 0x4A, 0x39, 0x15, 0x15, 0x2D,
                 0x33},
     14, 0},
    {0xF0, (uint8_t[]){0x10}, 1, 0},
    {0xF3, (uint8_t[]){0x10}, 1, 0},
    {0xE0, (uint8_t[]){0x07}, 1, 0},
    {0xE1, (uint8_t[]){0x00}, 1, 0},
    {0xE2, (uint8_t[]){0x00}, 1, 0},
    {0xE3, (uint8_t[]){0x00}, 1, 0},
    {0xE4, (uint8_t[]){0xE0}, 1, 0},
    {0xE5, (uint8_t[]){0x06}, 1, 0},
    {0xE6, (uint8_t[]){0x21}, 1, 0},
    {0xE7, (uint8_t[]){0x01}, 1, 0},
    {0xE8, (uint8_t[]){0x05}, 1, 0},
    {0xE9, (uint8_t[]){0x02}, 1, 0},
    {0xEA, (uint8_t[]){0xDA}, 1, 0},
    {0xEB, (uint8_t[]){0x00}, 1, 0},
    {0xEC, (uint8_t[]){0x00}, 1, 0},
    {0xED, (uint8_t[]){0x0F}, 1, 0},
    {0xEE, (uint8_t[]){0x00}, 1, 0},
    {0xEF, (uint8_t[]){0x00}, 1, 0},
    {0xF8, (uint8_t[]){0x00}, 1, 0},
    {0xF9, (uint8_t[]){0x00}, 1, 0},
    {0xFA, (uint8_t[]){0x00}, 1, 0},
    {0xFB, (uint8_t[]){0x00}, 1, 0},
    {0xFC, (uint8_t[]){0x00}, 1, 0},
    {0xFD, (uint8_t[]){0x00}, 1, 0},
    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xFF, (uint8_t[]){0x00}, 1, 0},
    {0x60, (uint8_t[]){0x40}, 1, 0},
    {0x61, (uint8_t[]){0x04}, 1, 0},
    {0x62, (uint8_t[]){0x00}, 1, 0},
    {0x63, (uint8_t[]){0x42}, 1, 0},
    {0x64, (uint8_t[]){0xD9}, 1, 0},
    {0x65, (uint8_t[]){0x00}, 1, 0},
    {0x66, (uint8_t[]){0x00}, 1, 0},
    {0x67, (uint8_t[]){0x00}, 1, 0},
    {0x68, (uint8_t[]){0x00}, 1, 0},
    {0x69, (uint8_t[]){0x00}, 1, 0},
    {0x6A, (uint8_t[]){0x00}, 1, 0},
    {0x6B, (uint8_t[]){0x00}, 1, 0},
    {0x70, (uint8_t[]){0x40}, 1, 0},
    {0x71, (uint8_t[]){0x03}, 1, 0},
    {0x72, (uint8_t[]){0x00}, 1, 0},
    {0x73, (uint8_t[]){0x42}, 1, 0},
    {0x74, (uint8_t[]){0xD8}, 1, 0},
    {0x75, (uint8_t[]){0x00}, 1, 0},
    {0x76, (uint8_t[]){0x00}, 1, 0},
    {0x77, (uint8_t[]){0x00}, 1, 0},
    {0x78, (uint8_t[]){0x00}, 1, 0},
    {0x79, (uint8_t[]){0x00}, 1, 0},
    {0x7A, (uint8_t[]){0x00}, 1, 0},
    {0x7B, (uint8_t[]){0x00}, 1, 0},
    {0x80, (uint8_t[]){0x48}, 1, 0},
    {0x81, (uint8_t[]){0x00}, 1, 0},
    {0x82, (uint8_t[]){0x06}, 1, 0},
    {0x83, (uint8_t[]){0x02}, 1, 0},
    {0x84, (uint8_t[]){0xD6}, 1, 0},
    {0x85, (uint8_t[]){0x04}, 1, 0},
    {0x86, (uint8_t[]){0x00}, 1, 0},
    {0x87, (uint8_t[]){0x00}, 1, 0},
    {0x88, (uint8_t[]){0x48}, 1, 0},
    {0x89, (uint8_t[]){0x00}, 1, 0},
    {0x8A, (uint8_t[]){0x08}, 1, 0},
    {0x8B, (uint8_t[]){0x02}, 1, 0},
    {0x8C, (uint8_t[]){0xD8}, 1, 0},
    {0x8D, (uint8_t[]){0x04}, 1, 0},
    {0x8E, (uint8_t[]){0x00}, 1, 0},
    {0x8F, (uint8_t[]){0x00}, 1, 0},
    {0x90, (uint8_t[]){0x48}, 1, 0},
    {0x91, (uint8_t[]){0x00}, 1, 0},
    {0x92, (uint8_t[]){0x0A}, 1, 0},
    {0x93, (uint8_t[]){0x02}, 1, 0},
    {0x94, (uint8_t[]){0xDA}, 1, 0},
    {0x95, (uint8_t[]){0x04}, 1, 0},
    {0x96, (uint8_t[]){0x00}, 1, 0},
    {0x97, (uint8_t[]){0x00}, 1, 0},
    {0x98, (uint8_t[]){0x48}, 1, 0},
    {0x99, (uint8_t[]){0x00}, 1, 0},
    {0x9A, (uint8_t[]){0x0C}, 1, 0},
    {0x9B, (uint8_t[]){0x02}, 1, 0},
    {0x9C, (uint8_t[]){0xDC}, 1, 0},
    {0x9D, (uint8_t[]){0x04}, 1, 0},
    {0x9E, (uint8_t[]){0x00}, 1, 0},
    {0x9F, (uint8_t[]){0x00}, 1, 0},
    {0xA0, (uint8_t[]){0x48}, 1, 0},
    {0xA1, (uint8_t[]){0x00}, 1, 0},
    {0xA2, (uint8_t[]){0x05}, 1, 0},
    {0xA3, (uint8_t[]){0x02}, 1, 0},
    {0xA4, (uint8_t[]){0xD5}, 1, 0},
    {0xA5, (uint8_t[]){0x04}, 1, 0},
    {0xA6, (uint8_t[]){0x00}, 1, 0},
    {0xA7, (uint8_t[]){0x00}, 1, 0},
    {0xA8, (uint8_t[]){0x48}, 1, 0},
    {0xA9, (uint8_t[]){0x00}, 1, 0},
    {0xAA, (uint8_t[]){0x07}, 1, 0},
    {0xAB, (uint8_t[]){0x02}, 1, 0},
    {0xAC, (uint8_t[]){0xD7}, 1, 0},
    {0xAD, (uint8_t[]){0x04}, 1, 0},
    {0xAE, (uint8_t[]){0x00}, 1, 0},
    {0xAF, (uint8_t[]){0x00}, 1, 0},
    {0xB0, (uint8_t[]){0x48}, 1, 0},
    {0xB1, (uint8_t[]){0x00}, 1, 0},
    {0xB2, (uint8_t[]){0x09}, 1, 0},
    {0xB3, (uint8_t[]){0x02}, 1, 0},
    {0xB4, (uint8_t[]){0xD9}, 1, 0},
    {0xB5, (uint8_t[]){0x04}, 1, 0},
    {0xB6, (uint8_t[]){0x00}, 1, 0},
    {0xB7, (uint8_t[]){0x00}, 1, 0},

    {0xB8, (uint8_t[]){0x48}, 1, 0},
    {0xB9, (uint8_t[]){0x00}, 1, 0},
    {0xBA, (uint8_t[]){0x0B}, 1, 0},
    {0xBB, (uint8_t[]){0x02}, 1, 0},
    {0xBC, (uint8_t[]){0xDB}, 1, 0},
    {0xBD, (uint8_t[]){0x04}, 1, 0},
    {0xBE, (uint8_t[]){0x00}, 1, 0},
    {0xBF, (uint8_t[]){0x00}, 1, 0},
    {0xC0, (uint8_t[]){0x10}, 1, 0},
    {0xC1, (uint8_t[]){0x47}, 1, 0},
    {0xC2, (uint8_t[]){0x56}, 1, 0},
    {0xC3, (uint8_t[]){0x65}, 1, 0},
    {0xC4, (uint8_t[]){0x74}, 1, 0},
    {0xC5, (uint8_t[]){0x88}, 1, 0},
    {0xC6, (uint8_t[]){0x99}, 1, 0},
    {0xC7, (uint8_t[]){0x01}, 1, 0},
    {0xC8, (uint8_t[]){0xBB}, 1, 0},
    {0xC9, (uint8_t[]){0xAA}, 1, 0},
    {0xD0, (uint8_t[]){0x10}, 1, 0},
    {0xD1, (uint8_t[]){0x47}, 1, 0},
    {0xD2, (uint8_t[]){0x56}, 1, 0},
    {0xD3, (uint8_t[]){0x65}, 1, 0},
    {0xD4, (uint8_t[]){0x74}, 1, 0},
    {0xD5, (uint8_t[]){0x88}, 1, 0},
    {0xD6, (uint8_t[]){0x99}, 1, 0},
    {0xD7, (uint8_t[]){0x01}, 1, 0},
    {0xD8, (uint8_t[]){0xBB}, 1, 0},
    {0xD9, (uint8_t[]){0xAA}, 1, 0},
    {0xF3, (uint8_t[]){0x01}, 1, 0},
    {0xF0, (uint8_t[]){0x00}, 1, 0},
    {0x21, (uint8_t[]){0x00}, 1, 0},
    {0x11, (uint8_t[]){0x00}, 1, 120},
    {0x29, (uint8_t[]){0x00}, 1, 0},
};

class CustomBoard : public WifiBoard {
private:
#if CONFIG_WAVESHARE_1_85C_HOME
    static constexpr uint16_t kBootLongPressMs = 3000;
    static constexpr uint16_t kBootShortPressMs = 300;
#else
    static constexpr uint16_t kBootLongPressMs = 0;
    static constexpr uint16_t kBootShortPressMs = 0;
#endif
    Button boot_button_;
    i2c_master_bus_handle_t i2c_bus_;
    esp_io_expander_handle_t io_expander = NULL;
    LcdDisplay* display_;
#if CONFIG_WAVESHARE_1_85C_HOME
    // The board and these handles live for the firmware's lifetime. Failed
    // initialization releases the handles before falling back to BOOT/voice.
    esp_lcd_panel_io_handle_t touch_io_ = nullptr;
    esp_lcd_touch_handle_t touch_ = nullptr;
    TaskHandle_t touch_task_ = nullptr;
    std::atomic_bool touch_action_pending_{false};
    HomeBatteryStatus home_battery_status_;
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
    HomeTfUsbStorage home_tf_usb_storage_;
#endif

    static void TouchInterrupt(esp_lcd_touch_handle_t touch) {
        auto* board = static_cast<CustomBoard*>(touch->config.user_data);
        BaseType_t task_woken = pdFALSE;
        if (board->touch_task_ != nullptr) {
            vTaskNotifyGiveFromISR(board->touch_task_, &task_woken);
        }
        if (task_woken) {
            portYIELD_FROM_ISR();
        }
    }

    void PollTouch() {
        HomeTouchGesture gesture;
        // A finger already down when the observer starts is not a complete tap.
        gesture.Reset();
#if CONFIG_WAVESHARE_1_85C_HOME_OFFLINE
        uint64_t menu_generation = display_->NetworkMenuGeneration();
#endif
        bool active = false;
        uint32_t retry_ms = 0;
        uint64_t last_warning_ms = 0;
        bool warned = false;
        for (;;) {
            if (!active) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            } else {
                vTaskDelay(pdMS_TO_TICKS(HOME_TOUCH_POLL_INTERVAL_MS));
                ulTaskNotifyTake(pdTRUE, 0);
            }
#if CONFIG_WAVESHARE_1_85C_HOME_OFFLINE
            const uint64_t generation = display_->NetworkMenuGeneration();
            if (generation != menu_generation) {
                gesture.ResetForMenuChange();
                menu_generation = generation;
            }
            const bool menu_open = (generation & 1) != 0;
#endif
            const uint64_t now_ms = esp_timer_get_time() / 1000;
            uint8_t point_count = 0;
            esp_lcd_touch_point_data_t point = {};
            // This CST816S driver clamps the controller count to one point; it
            // cannot provide a reliable multi-finger rejection signal.
            esp_err_t err = esp_lcd_touch_read_data(touch_);
            if (err == ESP_OK) {
                err = esp_lcd_touch_get_data(touch_, &point, &point_count, 1);
            }
            if (err == ESP_OK && point_count != 0 &&
                (point.x >= DISPLAY_WIDTH || point.y >= DISPLAY_HEIGHT)) {
                err = ESP_ERR_INVALID_RESPONSE;
            }
            if (err != ESP_OK) {
                gesture.Update(now_ms, false, 0);
                if (!warned || now_ms - last_warning_ms >= 10000) {
                    ESP_LOGW(TAG, "Touch read failed: %s", esp_err_to_name(err));
                    last_warning_ms = now_ms;
                    warned = true;
                }
                // The component also logs read failures. Back off outside the
                // main/audio tasks so an absent controller cannot flood logs.
                retry_ms = retry_ms == 0 ? 1000 : retry_ms * 2;
                if (retry_ms > 10000) {
                    retry_ms = 10000;
                }
                vTaskDelay(pdMS_TO_TICKS(retry_ms));
                active = true;
                continue;
            }
            retry_ms = 0;
#if CONFIG_WAVESHARE_1_85C_HOME_OFFLINE
            const bool triggered =
                menu_open ? gesture.UpdateMenu(now_ms, true, point_count, point.x, point.y)
                          : gesture.Update(now_ms, true, point_count, point.x, point.y);
            if (triggered && !touch_action_pending_.exchange(true)) {
                const auto x = gesture.tap_x();
                const auto y = gesture.tap_y();
                Application::GetInstance().Schedule([this, generation, menu_open, x, y]() {
                    auto& app = Application::GetInstance();
                    // A queued release belongs to exactly one menu lifetime. Opening or
                    // closing a menu must not reinterpret old taps as another action.
                    if (display_->NetworkMenuGeneration() == generation &&
                        app.IsNetworkMenuOpen() == menu_open) {
                        if (menu_open) {
                            app.HandleHomeTouch(x, y);
                        } else {
                            auto* backlight = GetBacklight();
                            if (backlight != nullptr) {
                                const esp_err_t err =
                                    backlight->SetDisplayOff(!backlight->display_off());
#if CONFIG_HOME_LOCAL_LOGS
                                HomeLocalLog::GetInstance().Record("screen_toggle", "touch", 0,
                                    std::string(backlight->display_off() ? "off" : "on") + " error=" + std::to_string(err));
#endif
                                if (err != ESP_OK) {
                                    ESP_LOGW(TAG, "Touch backlight toggle failed: %s",
                                             esp_err_to_name(err));
                                }
                            }
                        }
                    }
                    touch_action_pending_.store(false);
                });
            }
#else
            if (gesture.Update(now_ms, true, point_count, point.x, point.y) &&
                !touch_action_pending_.exchange(true)) {
                Application::GetInstance().Schedule([this]() {
                    auto* backlight = GetBacklight();
                    if (backlight != nullptr) {
                        const esp_err_t err = backlight->SetDisplayOff(!backlight->display_off());
                        if (err != ESP_OK) {
                            ESP_LOGW(TAG, "Touch backlight toggle failed: %s",
                                     esp_err_to_name(err));
                        }
                    }
                    touch_action_pending_.store(false);
                });
            }
#endif
            active = gesture.NeedsPolling();
        }
    }

    void InitializeHomeTouch() {
        // Preserve the component's IO values without depending on SDK field order.
        esp_lcd_panel_io_i2c_config_t io_config = {};
        io_config.dev_addr = ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS;
        io_config.scl_speed_hz = 100000;
        io_config.control_phase_bytes = 1;
        io_config.lcd_cmd_bits = 8;
        io_config.flags.disable_control_phase = true;
        esp_err_t err = esp_lcd_new_panel_io_i2c(i2c_bus_, &io_config, &touch_io_);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Touch IO unavailable: %s", esp_err_to_name(err));
            return;
        }
        esp_lcd_touch_config_t touch_config = {};
        touch_config.x_max = DISPLAY_WIDTH - 1;
        touch_config.y_max = DISPLAY_HEIGHT - 1;
        touch_config.rst_gpio_num = TP_PIN_NUM_RST;
        touch_config.int_gpio_num = TP_PIN_NUM_INT;
        touch_config.user_data = this;
        // EXIO0/1 have already reset LCD/touch. GPIO4 only wakes this task;
        // no bus access or application work happens in the interrupt handler.
        err = esp_lcd_touch_new_i2c_cst816s(touch_io_, &touch_config, &touch_);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Touch controller unavailable: %s", esp_err_to_name(err));
            esp_lcd_panel_io_del(touch_io_);
            touch_io_ = nullptr;
            return;
        }
        if (xTaskCreate([](void* arg) { static_cast<CustomBoard*>(arg)->PollTouch(); },
                        "home_touch", 3072, this, 2, &touch_task_) != pdPASS) {
            ESP_LOGW(TAG, "Touch task unavailable");
            esp_lcd_touch_del(touch_);
            touch_ = nullptr;
            esp_lcd_panel_io_del(touch_io_);
            touch_io_ = nullptr;
            return;
        }
        err = esp_lcd_touch_register_interrupt_callback(touch_, TouchInterrupt);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Touch interrupt unavailable: %s", esp_err_to_name(err));
            gpio_intr_disable(TP_PIN_NUM_INT);
            esp_lcd_touch_register_interrupt_callback(touch_, nullptr);
            vTaskDelete(touch_task_);
            touch_task_ = nullptr;
            esp_lcd_touch_del(touch_);
            touch_ = nullptr;
            esp_lcd_panel_io_del(touch_io_);
            touch_io_ = nullptr;
            return;
        }
        // Observe a clean initial sample, including a finger held during boot.
        xTaskNotifyGive(touch_task_);
        ESP_LOGI(TAG, "HOME touch double-tap enabled (single-point controller)");
    }
#endif

    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = I2C_SDA_IO,
            .scl_io_num = I2C_SCL_IO,
            .clk_source = I2C_CLK_SRC_DEFAULT,
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeTca9554(void) {
        esp_err_t ret = esp_io_expander_new_i2c_tca9554(i2c_bus_, I2C_ADDRESS, &io_expander);
        if (ret != ESP_OK)
            ESP_LOGE(TAG, "TCA9554 create returned error");

        // uint32_t input_level_mask = 0;
        // ret = esp_io_expander_set_dir(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1,
        // IO_EXPANDER_INPUT);               // 设置引脚 EXIO0 和 EXIO1 模式为输入 ret =
        // esp_io_expander_get_level(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1,
        // &input_level_mask);             // 获取引脚 EXIO0 和 EXIO1 的电平状态,存放在
        // input_level_mask 中

        // ret = esp_io_expander_set_dir(io_expander, IO_EXPANDER_PIN_NUM_2 | IO_EXPANDER_PIN_NUM_3,
        // IO_EXPANDER_OUTPUT);              // 设置引脚 EXIO2 和 EXIO3 模式为输出 ret =
        // esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_2 | IO_EXPANDER_PIN_NUM_3, 1);
        // // 将引脚电平设置为 1 ret = esp_io_expander_print_state(io_expander); // 打印引脚状态

        ret = esp_io_expander_set_dir(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1,
                                      IO_EXPANDER_OUTPUT);  // 设置引脚 EXIO0 和 EXIO1 模式为输出
        ESP_ERROR_CHECK(ret);
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1,
                                        1);  // 复位 LCD 与 TouchPad
        ESP_ERROR_CHECK(ret);
        vTaskDelay(pdMS_TO_TICKS(300));
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1,
                                        0);  // 复位 LCD 与 TouchPad
        ESP_ERROR_CHECK(ret);
        vTaskDelay(pdMS_TO_TICKS(300));
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1,
                                        1);  // 复位 LCD 与 TouchPad
        ESP_ERROR_CHECK(ret);
    }

    void InitializeSpi() {
        ESP_LOGI(TAG, "Initialize QSPI bus");

        const spi_bus_config_t bus_config = TAIJIPI_ST77916_PANEL_BUS_QSPI_CONFIG(
            QSPI_PIN_NUM_LCD_PCLK, QSPI_PIN_NUM_LCD_DATA0, QSPI_PIN_NUM_LCD_DATA1,
            QSPI_PIN_NUM_LCD_DATA2, QSPI_PIN_NUM_LCD_DATA3, QSPI_LCD_H_RES * 80 * sizeof(uint16_t));
        ESP_ERROR_CHECK(spi_bus_initialize(QSPI_LCD_HOST, &bus_config, SPI_DMA_CH_AUTO));
    }

    void Initializest77916Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        ESP_LOGI(TAG, "Install panel IO");

        esp_lcd_panel_io_spi_config_t io_config = {
            .cs_gpio_num = QSPI_PIN_NUM_LCD_CS,
            .dc_gpio_num = GPIO_NUM_NC,
            .spi_mode = 0,
            .pclk_hz = 3 * 1000 * 1000,
            .trans_queue_depth = 10,
            .on_color_trans_done = NULL,
            .user_ctx = NULL,
            .lcd_cmd_bits = 32,
            .lcd_param_bits = 8,
            .flags =
                {
                    .dc_low_on_data = 0,
                    .octal_mode = 0,
                    .quad_mode = 1,
                    .sio_mode = 0,
                    .lsb_first = 0,
                    .cs_high_active = 0,
                },
        };
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)QSPI_LCD_HOST,
                                                 &io_config, &panel_io));

        ESP_LOGI(TAG, "Install ST77916 panel driver");

        st77916_vendor_config_t vendor_config = {
            .flags =
                {
                    .use_qspi_interface = 1,
                },
        };

        printf(
            "-------------------------------------- Version selection "
            "-------------------------------------- \r\n");
        esp_err_t ret;
        int lcd_cmd = 0x04;
        uint8_t register_data[4];
        size_t param_size = sizeof(register_data);
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= LCD_OPCODE_READ_CMD << 24;  // Use the read opcode instead of write
        ret = esp_lcd_panel_io_rx_param(panel_io, lcd_cmd, register_data, param_size);
        if (ret == ESP_OK) {
            printf("Register 0x04 data: %02x %02x %02x %02x\n", register_data[0], register_data[1],
                   register_data[2], register_data[3]);
        } else {
            printf("Failed to read register 0x04, error code: %d\n", ret);
        }
        // panel_io_spi_del(io_handle);
        io_config.pclk_hz = 80 * 1000 * 1000;
        if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)QSPI_LCD_HOST, &io_config,
                                     &panel_io) != ESP_OK) {
            printf("Failed to set LCD communication parameters -- SPI\r\n");
            return;
        }
        printf("LCD communication parameters are set successfully -- SPI\r\n");

        // Check register values and configure accordingly
        if (register_data[0] == 0x00 && register_data[1] == 0x7F && register_data[2] == 0x7F &&
            register_data[3] == 0x7F) {
            // Handle the case where the register data matches this pattern
            printf("Vendor-specific initialization for case 1.\n");
        } else if (register_data[0] == 0x00 && register_data[1] == 0x02 &&
                   register_data[2] == 0x7F && register_data[3] == 0x7F) {
            // Provide vendor-specific initialization commands if register data matches this pattern
            vendor_config.init_cmds = vendor_specific_init_new;
            vendor_config.init_cmds_size =
                sizeof(vendor_specific_init_new) / sizeof(st77916_lcd_init_cmd_t);
            printf("Vendor-specific initialization for case 2.\n");
        }
        printf(
            "------------------------------------- End of version "
            "selection------------------------------------- \r\n");

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = QSPI_LCD_BIT_PER_PIXEL;
        panel_config.reset_gpio_num = QSPI_PIN_NUM_LCD_RST;
        panel_config.vendor_config = &vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st77916(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_disp_on_off(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);

        display_ = new SpiLcdDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                     DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                     DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeButtons() {
#if CONFIG_WAVESHARE_1_85C_HOME_OFFLINE
        boot_button_.OnClick([]() {
            Application::GetInstance().Schedule(
                []() { Application::GetInstance().PrimaryButtonPressed(); });
        });
        boot_button_.OnLongPress([]() {
            Application::GetInstance().Schedule(
                []() { Application::GetInstance().NetworkMenuPressed(); });
        });
        // BUTTON_LONG_PRESS_START and BUTTON_SINGLE_CLICK are mutually exclusive
        // in the button component; release of the opening hold cannot confirm.
        boot_button_.OnDoubleClick([]() {
            Application::GetInstance().Schedule(
                []() { Application::GetInstance().ToggleListeningPause(); });
        });
        boot_button_.OnPressUp([]() { ESP_LOGI(TAG, "BOOT released"); });
#else
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
#if CONFIG_WAVESHARE_1_85C_HOME
            auto state = app.GetDeviceState();
            if (state == kDeviceStateWifiConfiguring || state == kDeviceStateAudioTesting) {
                app.ToggleChatState();
            } else {
                app.PrimaryButtonPressed();
            }
#else
            app.ToggleChatState();
#endif
        });
#if CONFIG_WAVESHARE_1_85C_HOME
        boot_button_.OnPressUp([]() { ESP_LOGI(TAG, "BOOT released"); });
        boot_button_.OnDoubleClick([]() { Application::GetInstance().ToggleListeningPause(); });
#endif
#endif
    }

public:
    CustomBoard() : boot_button_(BOOT_BUTTON_GPIO, false, kBootLongPressMs, kBootShortPressMs) {
        InitializeI2c();
        InitializeTca9554();
#if CONFIG_WAVESHARE_1_85C_HOME_USB_MSC
        home_tf_usb_storage_.Start(io_expander);
#endif
        InitializeSpi();
        Initializest77916Display();
        InitializeButtons();
        GetBacklight()->RestoreBrightness();
#if CONFIG_WAVESHARE_1_85C_HOME
        InitializeHomeTouch();
        home_battery_status_.Start(HOME_BATTERY_ADC_PIN);
#endif
    }
#ifdef CONFIG_VERSION_1_0
    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplex audio_codec(
            AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_SPK_GPIO_BCLK,
            AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, I2S_STD_SLOT_LEFT,
            AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN,
            I2S_STD_SLOT_RIGHT);  // I2S_STD_SLOT_LEFT / I2S_STD_SLOT_RIGHT / I2S_STD_SLOT_BOTH

        return &audio_codec;
    }
#endif

#ifdef CONFIG_VERSION_2_0
    virtual AudioCodec* GetAudioCodec() override {
        static BoxAudioCodec audio_codec(
            i2c_bus_, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR, AUDIO_CODEC_ES7210_ADDR,
            AUDIO_INPUT_REFERENCE);
        return &audio_codec;
    }
#endif

#if CONFIG_WAVESHARE_1_85C_HOME
    BatteryStatus GetBatteryStatus() const override { return home_battery_status_.GetStatus(); }
#endif

    virtual Display* GetDisplay() override { return display_; }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }
};

DECLARE_BOARD(CustomBoard);
