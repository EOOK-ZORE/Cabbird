#pragma once

namespace cabbird {

// Window messages retain short taps between frames. Physical key edges also
// cover games or other window hooks that suppress legacy key messages. Never use
// GetAsyncKeyState's shared, consumable low bit to detect a menu press.
class PlatformMenuHotkey final {
public:
    void Configure(unsigned virtual_key, int asynchronous_key_state) noexcept {
        if (virtual_key_ == virtual_key) return;
        virtual_key_ = virtual_key;
        pending_toggle_ = false;
        down_ = (asynchronous_key_state & 0x8000) != 0;
    }

    void RecordKeyDown(unsigned virtual_key, bool repeated) noexcept {
        if (virtual_key == virtual_key_) {
            if (!repeated && !down_) pending_toggle_ = !pending_toggle_;
            down_ = true;
        }
    }

    void RecordKeyUp(unsigned virtual_key) noexcept {
        if (virtual_key == virtual_key_) down_ = false;
    }

    void Reset() noexcept { pending_toggle_ = false; }

    [[nodiscard]] bool Consume(
        bool recording_menu_key, bool focused, int asynchronous_key_state) noexcept {
        const bool down = (asynchronous_key_state & 0x8000) != 0;
        const bool pressed = pending_toggle_ || (down && !down_);
        pending_toggle_ = false;
        // Keep sampling even outside focus/while recording so a held key does
        // not become a new press when either gate opens again.
        down_ = down;
        return !recording_menu_key && focused && pressed;
    }

private:
    unsigned virtual_key_{};
    bool pending_toggle_{};
    bool down_{};
};

[[nodiscard]] constexpr bool ShouldTogglePlatformMenus(
    const bool recording_menu_key, const int asynchronous_key_state) noexcept {
    return !recording_menu_key && (asynchronous_key_state & 1) != 0;
}

}  // namespace cabbird
