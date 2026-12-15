#ifndef HOME_TF_USB_POLICY_H_
#define HOME_TF_USB_POLICY_H_

#include <cstdint>

class HomeTfUsbPolicy {
public:
    enum class StorageOwner {
        None,
        App,
        UsbHost,
    };

    static constexpr int64_t kSuspendReturnToAppUs = 1500LL * 1000LL;

    void OnCardInitialized(bool present) {
        card_present_ = present;
        if (!present) {
            desired_owner_ = StorageOwner::None;
            return;
        }
        desired_owner_ = ComputeOwner(last_now_us_);
    }

    void OnUsbState(bool mounted, bool suspended, int64_t now_us) {
        last_now_us_ = now_us;
        if (!mounted) {
            usb_attached_ = false;
            usb_suspended_ = false;
            host_ejected_ = false;
        } else {
            if (!usb_attached_) {
                usb_attached_ = true;
                usb_suspended_ = false;
                host_ejected_ = false;
            }
            if (suspended) {
                if (!usb_suspended_) {
                    usb_suspended_ = true;
                    suspend_since_us_ = now_us;
                } else if (now_us >= suspend_since_us_ &&
                           (now_us - suspend_since_us_) >= kSuspendReturnToAppUs) {
                    // Self-powered cable unplug without VBUS GPIO stays suspended;
                    // clear host_ejected_ so a subsequent replug/resume re-exposes MSC.
                    host_ejected_ = false;
                }
            } else {
                usb_suspended_ = false;
            }
        }
        desired_owner_ = ComputeOwner(now_us);
    }

    void OnHostEjected() {
        if (usb_attached_) {
            host_ejected_ = true;
            desired_owner_ = ComputeOwner(last_now_us_);
        }
    }

    bool card_present() const { return card_present_; }
    bool usb_attached() const { return usb_attached_; }
    bool usb_suspended() const { return usb_suspended_; }
    bool host_ejected() const { return host_ejected_; }
    StorageOwner desired_owner() const { return desired_owner_; }

private:
    StorageOwner ComputeOwner(int64_t now_us) const {
        if (!card_present_) {
            return StorageOwner::None;
        }
        if (!usb_attached_ || host_ejected_) {
            return StorageOwner::App;
        }
        if (usb_suspended_ && now_us >= suspend_since_us_ &&
            (now_us - suspend_since_us_) >= kSuspendReturnToAppUs) {
            return StorageOwner::App;
        }
        return StorageOwner::UsbHost;
    }

    bool card_present_ = false;
    bool usb_attached_ = false;
    bool usb_suspended_ = false;
    bool host_ejected_ = false;
    int64_t suspend_since_us_ = 0;
    int64_t last_now_us_ = 0;
    StorageOwner desired_owner_ = StorageOwner::None;
};

#endif  // HOME_TF_USB_POLICY_H_
