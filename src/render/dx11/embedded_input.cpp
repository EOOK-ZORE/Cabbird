#include "cabbird/unitymem_compat.hpp"
#include "embedded_host_internal.hpp"
#include "embedded_input_policy.hpp"

#include "cabbird/host_ui_service.hpp"

#include <imgui.h>
#include <backends/imgui_impl_win32.h>

#include <imm.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <optional>
#include <string>

#if defined(_MSC_VER)
#pragma comment(lib, "imm32.lib")
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND window, UINT message, WPARAM wparam, LPARAM lparam);

namespace cabbird::embedded {
namespace {

bool IsMouseMessage(UINT message) noexcept {
    return message >= WM_MOUSEFIRST && message <= WM_MOUSELAST;
}

bool IsKeyboardMessage(UINT message) noexcept {
    switch (message) {
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        return true;
    default:
        return false;
    }
}

bool IsKeyboardReleaseMessage(UINT message) noexcept {
    return message == WM_KEYUP || message == WM_SYSKEYUP;
}

bool IsTextMessage(UINT message) noexcept {
    switch (message) {
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
    case WM_UNICHAR:
        return true;
    default:
        return false;
    }
}

bool IsImeMessage(UINT message) noexcept {
    switch (message) {
    case WM_IME_SETCONTEXT:
    case WM_IME_NOTIFY:
    case WM_IME_CONTROL:
    case WM_IME_COMPOSITIONFULL:
    case WM_IME_SELECT:
    case WM_IME_CHAR:
    case WM_IME_REQUEST:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_ENDCOMPOSITION:
    case WM_IME_COMPOSITION:
        return true;
    default:
        return false;
    }
}

bool IsImeTextMessage(UINT message) noexcept {
    return message == WM_IME_CHAR || message == WM_IME_COMPOSITION;
}

bool IsClipboardMessage(UINT message) noexcept {
    switch (message) {
    case WM_PASTE:
    case WM_COPY:
    case WM_CUT:
    case WM_CLEAR:
        return true;
    default:
        return false;
    }
}

bool IsFocusMessage(UINT message) noexcept {
    return message == WM_SETFOCUS || message == WM_KILLFOCUS ||
        message == WM_INPUTLANGCHANGE;
}

bool IsFocusLossMessage(UINT message, WPARAM wparam) noexcept {
    return message == WM_KILLFOCUS || message == WM_DESTROY ||
        message == WM_NCDESTROY ||
        (message == WM_ACTIVATEAPP && wparam == FALSE);
}

void ClearInputMailbox(
    EmbeddedInputMailbox& mailbox, cabbird::InputResetReason reason) noexcept {
    mailbox.menu_hotkey.Reset();
    mailbox.hide_all_hotkey.Reset();
    mailbox.frame = {};
    mailbox.pressed_since_drain.fill(false);
    mailbox.mouse_pressed_since_drain.fill(false);
    mailbox.last_published_mouse_x = 0.0F;
    mailbox.last_published_mouse_y = 0.0F;
    mailbox.pending_wheel_delta = 0;
    mailbox.mouse_position_published = false;
    mailbox.last_foreground_focused.store(false, std::memory_order_release);
    mailbox.reset_pending = true;
    mailbox.reset_reason = reason;
}

void UpdateModifiers(cabbird::InputFrameState& frame) noexcept {
    const bool shift = frame.keys[VK_SHIFT] || frame.keys[VK_LSHIFT] ||
        frame.keys[VK_RSHIFT];
    const bool control = frame.keys[VK_CONTROL] || frame.keys[VK_LCONTROL] ||
        frame.keys[VK_RCONTROL];
    const bool alt = frame.keys[VK_MENU] || frame.keys[VK_LMENU] ||
        frame.keys[VK_RMENU];
    const bool super = frame.keys[VK_LWIN] || frame.keys[VK_RWIN];
    frame.modifiers =
        (shift ? cabbird::ToMask(cabbird::InputModifier::Shift) : 0U) |
        (control ? cabbird::ToMask(cabbird::InputModifier::Control) : 0U) |
        (alt ? cabbird::ToMask(cabbird::InputModifier::Alt) : 0U) |
        (super ? cabbird::ToMask(cabbird::InputModifier::Super) : 0U);
}

UINT NormalizeModifierVirtualKey(UINT virtual_key, LPARAM lparam) noexcept {
    switch (virtual_key) {
    case VK_SHIFT: {
        const UINT scan_code = static_cast<UINT>((lparam >> 16U) & 0xffU);
        const UINT translated = MapVirtualKeyW(scan_code, MAPVK_VSC_TO_VK_EX);
        return translated == VK_LSHIFT || translated == VK_RSHIFT
            ? translated
            : virtual_key;
    }
    case VK_CONTROL:
        return (lparam & 0x01000000L) != 0 ? VK_RCONTROL : VK_LCONTROL;
    case VK_MENU:
        return (lparam & 0x01000000L) != 0 ? VK_RMENU : VK_LMENU;
    default:
        return virtual_key;
    }
}

void RecordKeyboardMessage(
    EmbeddedInputMailbox& mailbox, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    if (!IsKeyboardMessage(message) || wparam == 0 ||
        wparam >= cabbird::kInputKeyCount) {
        return;
    }
    const bool down = !IsKeyboardReleaseMessage(message);
    const UINT virtual_key = static_cast<UINT>(wparam);
    mailbox.frame.keys[virtual_key] = down;
    if (down) mailbox.pressed_since_drain[virtual_key] = true;
    const UINT normalized = NormalizeModifierVirtualKey(virtual_key, lparam);
    if (down) {
        mailbox.menu_hotkey.RecordKeyDown(normalized, (lparam & 0x40000000L) != 0);
        mailbox.hide_all_hotkey.RecordKeyDown(normalized, (lparam & 0x40000000L) != 0);
    } else {
        mailbox.menu_hotkey.RecordKeyUp(normalized);
        mailbox.hide_all_hotkey.RecordKeyUp(normalized);
    }
    if (normalized < cabbird::kInputKeyCount) {
        mailbox.frame.keys[normalized] = down;
        if (down) mailbox.pressed_since_drain[normalized] = true;
    }
    UpdateModifiers(mailbox.frame);
}

int MouseButtonForMessage(UINT message, WPARAM wparam) noexcept {
    switch (message) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
        return 0;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
    case WM_RBUTTONUP:
        return 1;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
    case WM_MBUTTONUP:
        return 2;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
    case WM_XBUTTONUP:
        return GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? 3 : 4;
    default:
        return -1;
    }
}

bool IsMouseButtonRelease(UINT message) noexcept {
    return message == WM_LBUTTONUP || message == WM_RBUTTONUP ||
        message == WM_MBUTTONUP || message == WM_XBUTTONUP;
}

void RecordMouseMessage(
    EmbeddedInputMailbox& mailbox, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    const int button = MouseButtonForMessage(message, wparam);
    if (message == WM_MOUSEMOVE || button >= 0) {
        mailbox.frame.mouse_x = static_cast<float>(static_cast<short>(LOWORD(lparam)));
        mailbox.frame.mouse_y = static_cast<float>(static_cast<short>(HIWORD(lparam)));
    }
    if (button >= 0 && static_cast<std::size_t>(button) < mailbox.frame.mouse_buttons.size()) {
        const auto index = static_cast<std::size_t>(button);
        const bool down = !IsMouseButtonRelease(message);
        mailbox.frame.mouse_buttons[index] = down;
        if (down) mailbox.mouse_pressed_since_drain[index] = true;
    }
    if (message == WM_MOUSEWHEEL) {
        const std::int64_t delta = static_cast<std::int64_t>(GET_WHEEL_DELTA_WPARAM(wparam));
        const std::int64_t lower = (std::numeric_limits<std::int32_t>::min)();
        const std::int64_t upper = (std::numeric_limits<std::int32_t>::max)();
        mailbox.pending_wheel_delta = (std::clamp)(
            mailbox.pending_wheel_delta + delta, lower, upper);
    }
}

struct PolledAsyncInput final {
    bool foreground{};
    bool full_poll{};
    bool has_cursor{};
    float mouse_x{};
    float mouse_y{};
    cabbird::InputPollingInterest interest;
    std::array<bool, cabbird::kInputKeyCount> sampled_keys{};
    std::array<bool, 5> sampled_mouse_buttons{};
    std::array<bool, cabbird::kInputKeyCount> keys{};
    std::array<bool, 5> mouse_buttons{};
};

PolledAsyncInput SampleAsyncInputOutsideLock(
    const EmbeddedState& state,
    const bool was_foreground,
    const std::array<bool, cabbird::kInputKeyCount>& held_keys,
    const std::array<bool, 5>& held_mouse_buttons) noexcept {
    PolledAsyncInput polled;
    polled.foreground =
        state.window != nullptr && GetForegroundWindow() == state.window;
    if (!polled.foreground) return polled;

    if (state.plugins != nullptr) {
        polled.interest = state.plugins->InputPollingInterest();
    }
    polled.full_poll = !was_foreground || polled.interest.full_key_snapshot;

    constexpr UINT mouse_virtual_keys[]{
        VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
    if (polled.full_poll) {
        for (std::size_t key = 1; key < polled.keys.size(); ++key) {
            polled.keys[key] =
                (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0;
        }
        for (std::size_t index{}; index < std::size(mouse_virtual_keys); ++index) {
            polled.mouse_buttons[index] =
                (GetAsyncKeyState(static_cast<int>(mouse_virtual_keys[index])) & 0x8000) != 0;
        }
    } else {
        for (std::size_t key = 1; key < polled.keys.size(); ++key) {
            if (!polled.interest.watched_keys[key] && !held_keys[key]) continue;
            polled.sampled_keys[key] = true;
            polled.keys[key] =
                (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0;
        }
        for (std::size_t index{}; index < std::size(mouse_virtual_keys); ++index) {
            if (!polled.interest.watched_mouse_buttons[index] && !held_mouse_buttons[index]) {
                continue;
            }
            polled.sampled_mouse_buttons[index] = true;
            polled.mouse_buttons[index] =
                (GetAsyncKeyState(static_cast<int>(mouse_virtual_keys[index])) & 0x8000) != 0;
        }
    }

    POINT cursor{};
    if (state.window != nullptr && GetCursorPos(&cursor) &&
        ScreenToClient(state.window, &cursor)) {
        polled.has_cursor = true;
        polled.mouse_x = static_cast<float>(cursor.x);
        polled.mouse_y = static_cast<float>(cursor.y);
    }
    return polled;
}

void ApplyPolledAsyncInputLocked(
    const PolledAsyncInput& polled, EmbeddedInputMailbox& mailbox) noexcept {
    mailbox.last_foreground_focused.store(polled.foreground, std::memory_order_release);
    mailbox.frame.window_focused = polled.foreground;
    if (!polled.foreground) {
        mailbox.frame.keys.fill(false);
        mailbox.frame.mouse_buttons.fill(false);
        mailbox.pressed_since_drain.fill(false);
        mailbox.mouse_pressed_since_drain.fill(false);
        UpdateModifiers(mailbox.frame);
        return;
    }
    for (std::size_t key = 1; key < mailbox.frame.keys.size(); ++key) {
        if ((polled.full_poll || polled.sampled_keys[key]) &&
            !mailbox.pressed_since_drain[key]) {
            mailbox.frame.keys[key] = polled.keys[key];
        }
    }
    for (std::size_t index{}; index < polled.mouse_buttons.size(); ++index) {
        if ((polled.full_poll || polled.sampled_mouse_buttons[index]) &&
            !mailbox.mouse_pressed_since_drain[index]) {
            mailbox.frame.mouse_buttons[index] = polled.mouse_buttons[index];
        }
    }
    mailbox.pressed_since_drain.fill(false);
    mailbox.mouse_pressed_since_drain.fill(false);
    if (polled.has_cursor) {
        mailbox.frame.mouse_x = polled.mouse_x;
        mailbox.frame.mouse_y = polled.mouse_y;
    }
    UpdateModifiers(mailbox.frame);
}

struct DrainedInputFrame final {
    cabbird::InputFrameState frame;
    cabbird::InputResetReason reset_reason{cabbird::InputResetReason::None};
};

DrainedInputFrame DrainInputFrame(EmbeddedState& state) noexcept {
    EmbeddedInputMailbox& mailbox = state.input_mailbox;
    bool was_foreground{};
    std::array<bool, cabbird::kInputKeyCount> held_keys{};
    std::array<bool, 5> held_mouse_buttons{};
    {
        std::scoped_lock lock(mailbox.mutex);
        if (mailbox.reset_pending) {
            const cabbird::InputResetReason reason = mailbox.reset_reason;
            mailbox.reset_pending = false;
            mailbox.reset_reason = cabbird::InputResetReason::None;
            return {{}, reason};
        }
        was_foreground = mailbox.last_foreground_focused.load(std::memory_order_acquire);
        held_keys = mailbox.frame.keys;
        for (std::size_t index{}; index < held_mouse_buttons.size(); ++index) {
            held_mouse_buttons[index] = mailbox.frame.mouse_buttons[index];
        }
    }
    const PolledAsyncInput polled =
        SampleAsyncInputOutsideLock(state, was_foreground, held_keys, held_mouse_buttons);
    std::scoped_lock lock(mailbox.mutex);
    if (mailbox.reset_pending) {
        const cabbird::InputResetReason reason = mailbox.reset_reason;
        mailbox.reset_pending = false;
        mailbox.reset_reason = cabbird::InputResetReason::None;
        return {{}, reason};
    }

    ApplyPolledAsyncInputLocked(polled, mailbox);
    cabbird::InputFrameState frame = mailbox.frame;
    frame.timestamp_milliseconds = static_cast<std::uint64_t>(GetTickCount64());
    if (mailbox.mouse_position_published) {
        frame.mouse_delta_x = frame.mouse_x - mailbox.last_published_mouse_x;
        frame.mouse_delta_y = frame.mouse_y - mailbox.last_published_mouse_y;
    } else {
        frame.mouse_delta_x = 0.0F;
        frame.mouse_delta_y = 0.0F;
        mailbox.mouse_position_published = true;
    }
    mailbox.last_published_mouse_x = frame.mouse_x;
    mailbox.last_published_mouse_y = frame.mouse_y;
    frame.mouse_wheel_delta = static_cast<std::int32_t>(mailbox.pending_wheel_delta);
    mailbox.pending_wheel_delta = 0;
    frame.keys[0] = false;
    return {frame, cabbird::InputResetReason::None};
}

cabbird::InputUiCaptureState CurrentUiCapture() noexcept {
    cabbird::InputUiCaptureState capture;
    if (ImGui::GetCurrentContext() == nullptr || !cabbird::HostUiMenusCaptureMouse()) {
        return capture;
    }
    const ImGuiIO& io = ImGui::GetIO();
    capture.flags = cabbird::ToFlags(cabbird::InputCaptureFlag::Mouse);
    if (io.WantCaptureKeyboard) {
        capture.flags |= cabbird::ToFlags(cabbird::InputCaptureFlag::Keyboard);
    }
    if (io.WantTextInput || io.WantCaptureKeyboard) {
        capture.flags |= cabbird::ToFlags(cabbird::InputCaptureFlag::Text);
    }
    // This runs both immediately after NewFrame and after every plugin has
    // closed its windows. Use global queries so capture is valid without a
    // current ImGui window on either boundary.
    capture.item_hovered = ImGui::IsAnyItemHovered();
    capture.window_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow);
    capture.item_active = ImGui::IsAnyItemActive();
    return capture;
}

// WM_IME_COMPOSITION carries committed text separately from WM_CHAR on some
// IMEs. Queue the result string so an active ImGui InputText receives it even
// when the game window's original procedure does not translate the message.
void QueueImeResult(HWND window, LPARAM lparam, ImGuiIO& io) noexcept {
    try {
        if ((static_cast<std::uintptr_t>(lparam) & GCS_RESULTSTR) == 0) return;

        HIMC context = ImmGetContext(window);
        if (context == nullptr) return;
        const LONG byte_count = ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
        if (byte_count <= 0 || byte_count > 64 * 1024 ||
            (byte_count % static_cast<LONG>(sizeof(wchar_t))) != 0) {
            ImmReleaseContext(window, context);
            return;
        }

        std::wstring utf16(static_cast<std::size_t>(byte_count) / sizeof(wchar_t), L'\0');
        const LONG copied = ImmGetCompositionStringW(
            context, GCS_RESULTSTR, utf16.data(), byte_count);
        ImmReleaseContext(window, context);
        if (copied != byte_count || utf16.empty()) return;

        const int utf8_size = WideCharToMultiByte(
            CP_UTF8, 0, utf16.data(), static_cast<int>(utf16.size()), nullptr, 0, nullptr, nullptr);
        if (utf8_size <= 0) return;
        std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
        if (WideCharToMultiByte(
                CP_UTF8, 0, utf16.data(), static_cast<int>(utf16.size()), utf8.data(), utf8_size,
                nullptr, nullptr) == utf8_size) {
            io.AddInputCharactersUTF8(utf8.c_str());
        }
    } catch (...) {
        // Input delivery must never turn an allocation failure into a host crash.
    }
}

void QueueClipboardText(ImGuiIO& io) noexcept {
    try {
        const char* text = ImGui::GetClipboardText();
        if (text != nullptr && *text != '\0') io.AddInputCharactersUTF8(text);
    } catch (...) {
        // Clipboard providers are outside the renderer's failure boundary.
    }
}

void QueueUnicodeCharacter(WPARAM wparam, ImGuiIO& io) noexcept {
    if (wparam == UNICODE_NOCHAR || wparam == 0 || wparam > 0x10ffff) return;
    try {
        io.AddInputCharacter(static_cast<unsigned int>(wparam));
    } catch (...) {
        // A rejected character is preferable to unwinding through WndProc.
    }
}

void QueueImeCharacter(WPARAM wparam, ImGuiIO& io) noexcept {
    if (wparam == UNICODE_NOCHAR || wparam == 0 || wparam > 0xffff) return;
    try {
        io.AddInputCharacterUTF16(static_cast<ImWchar16>(wparam));
    } catch (...) {
        // A rejected IME code unit is preferable to unwinding through WndProc.
    }
}

std::optional<DWORD> RawInputType(LPARAM lparam) noexcept {
    RAWINPUTHEADER header{};
    UINT size = sizeof(header);
    if (GetRawInputData(
            reinterpret_cast<HRAWINPUT>(lparam), RID_HEADER, &header, &size,
            sizeof(RAWINPUTHEADER)) != sizeof(header)) {
        return std::nullopt;
    }
    return header.dwType;
}

LRESULT ForwardToGameWindowProc(
    EmbeddedState* state, HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    return state != nullptr && state->original_window_proc != nullptr
        ? CallWindowProcW(state->original_window_proc, window, message, wparam, lparam)
        : DefWindowProcW(window, message, wparam, lparam);
}

LRESULT CALLBACK EmbeddedWindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* state = g_state.load(std::memory_order_acquire);
    if (state != nullptr && state->renderer.load() == RendererLifecycle::Ready) {
        RecordEmbeddedInputMessage(*state, message, wparam, lparam);
    }
    if (state != nullptr && state->renderer.load() == RendererLifecycle::Ready &&
        !state->imgui_frame_skipped.load(std::memory_order_acquire) &&
        ImGui::GetCurrentContext() != nullptr) {
        // A locked window remains visible while menus are collapsed, but it
        // never owns input. The menu gate therefore precedes all ImGui flags.
        const bool menus_expanded = cabbird::HostUiMenusCaptureMouse();
        const ImGuiIO& io = ImGui::GetIO();
        const bool capture_mouse = menus_expanded;
        const bool capture_keyboard = menus_expanded && io.WantCaptureKeyboard;
        // WantTextInput is the explicit desktop/mobile text-input signal. On
        // desktop ImGui versions it is commonly false for InputText, while
        // WantCaptureKeyboard is true, so accept either signal for text.
        const bool capture_text = menus_expanded &&
            (io.WantTextInput || io.WantCaptureKeyboard);
        const bool mouse_message = IsMouseMessage(message);
        const auto raw_type = message == WM_INPUT ? RawInputType(lparam) : std::nullopt;
        const bool raw_mouse = raw_type == RIM_TYPEMOUSE;
        const bool raw_keyboard = raw_type == RIM_TYPEKEYBOARD;
        const bool keyboard_message = IsKeyboardMessage(message);
        const bool text_message = IsTextMessage(message);
        const bool ime_message = IsImeMessage(message);
        const bool clipboard_message = IsClipboardMessage(message);
        const bool focus_message = IsFocusMessage(message);

        if (ShouldForwardCollapsedClientCursorToGame(
                capture_mouse, message,
                static_cast<std::uint16_t>(LOWORD(lparam)))) {
            return ForwardToGameWindowProc(state, window, message, wparam, lparam);
        }

        if (capture_mouse && (mouse_message || raw_mouse)) {
            static_cast<void>(ImGui_ImplWin32_WndProcHandler(
                window, message, wparam, lparam));
        }
        if (capture_mouse && mouse_message) {
            return TRUE;
        }
        if ((capture_mouse && raw_mouse) || (capture_keyboard && raw_keyboard)) {
            // DefWindowProc performs the required WM_INPUT cleanup without
            // letting the game's procedure observe a captured packet.
            return DefWindowProcW(window, message, wparam, lparam);
        }

        // Keep ImGui's key state coherent across a menu transition. Release
        // messages are forwarded without ever being consumed by the game.
        const bool forward_keyboard = keyboard_message &&
            ((menus_expanded && capture_keyboard) || IsKeyboardReleaseMessage(message));
        const bool forward_text = text_message && capture_text;
        const bool forward_ime = ime_message && menus_expanded;
        const bool forward_clipboard = clipboard_message && capture_text;
        if (forward_keyboard || forward_text || forward_ime || forward_clipboard ||
            focus_message) {
            static_cast<void>(ImGui_ImplWin32_WndProcHandler(
                window, message, wparam, lparam));
            if (forward_ime && capture_text && IsImeTextMessage(message) &&
                message == WM_IME_COMPOSITION) {
                QueueImeResult(window, lparam, ImGui::GetIO());
            }
            if (forward_text && message == WM_UNICHAR) {
                QueueUnicodeCharacter(wparam, ImGui::GetIO());
            }
            if (forward_ime && capture_text && message == WM_IME_CHAR) {
                QueueImeCharacter(wparam, ImGui::GetIO());
            }
            if (forward_clipboard && message == WM_PASTE) QueueClipboardText(ImGui::GetIO());
        }

        if (capture_keyboard && keyboard_message) return TRUE;
        if (capture_text && (text_message || clipboard_message ||
                             (ime_message && IsImeTextMessage(message)))) {
            return TRUE;
        }
    }
    return ForwardToGameWindowProc(state, window, message, wparam, lparam);
}

}  // namespace

void RecordEmbeddedInputMessage(
    EmbeddedState& state, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    try {
        EmbeddedInputMailbox& mailbox = state.input_mailbox;
        std::scoped_lock lock(mailbox.mutex);
        if (IsFocusLossMessage(message, wparam)) {
            ClearInputMailbox(mailbox, cabbird::InputResetReason::FocusLost);
            return;
        }
        RecordKeyboardMessage(mailbox, message, wparam, lparam);
        RecordMouseMessage(mailbox, message, wparam, lparam);
    } catch (...) {
        // WndProc must not allow synchronization failures to unwind into the
        // game. A subsequent Render frame will reconcile physical input.
    }
}

EmbeddedMenuHotkeyActions ConsumeEmbeddedMenuHotkeys(
    EmbeddedState& state, unsigned menu_key, unsigned hide_all_key, bool recording_menu_key) {
    const bool focused =
        state.window != nullptr && GetForegroundWindow() == state.window;
    const int menu_key_state =
        menu_key != 0 ? GetAsyncKeyState(static_cast<int>(menu_key)) : 0;
    const int hide_all_key_state = hide_all_key != 0
        ? (hide_all_key == menu_key ? menu_key_state
                                    : GetAsyncKeyState(static_cast<int>(hide_all_key)))
        : 0;
    std::scoped_lock lock(state.input_mailbox.mutex);
    const auto consume = [&](cabbird::PlatformMenuHotkey& hotkey, unsigned key, int key_state) {
        hotkey.Configure(key, key_state);
        return hotkey.Consume(recording_menu_key, focused, key_state);
    };
    const bool toggle_menu = consume(state.input_mailbox.menu_hotkey, menu_key, menu_key_state);
    const bool toggle_hide_all =
        consume(state.input_mailbox.hide_all_hotkey, hide_all_key, hide_all_key_state);
    // A manually edited conflicting INI must not make one key run both actions.
    return {toggle_menu, toggle_hide_all && menu_key != hide_all_key};
}

bool PublishEmbeddedInputFrame(EmbeddedState& state) noexcept {
    if (state.plugins == nullptr) return false;
    try {
        const DrainedInputFrame drained = DrainInputFrame(state);
        if (drained.reset_reason != cabbird::InputResetReason::None) {
            state.plugins->ResetInput(drained.reset_reason);
            return false;
        }
        state.plugins->PublishInputFrame(drained.frame, CurrentUiCapture());
        return true;
    } catch (...) {
        try {
            std::scoped_lock lock(state.input_mailbox.mutex);
            ClearInputMailbox(state.input_mailbox, cabbird::InputResetReason::Explicit);
        } catch (...) {
        }
        return false;
    }
}

void PublishEmbeddedUiCapture(EmbeddedState& state) noexcept {
    if (state.plugins == nullptr) return;
    try {
        state.plugins->PublishUiCapture(CurrentUiCapture());
    } catch (...) {
        // Capture is advisory frame-local state. The next input ingress will
        // replace it, so renderer progress is more important than retrying.
    }
}

bool InstallEmbeddedInput(EmbeddedState& state) noexcept {
    state.input_installed = false;
    state.input_install_error = ERROR_SUCCESS;
    if (state.window == nullptr || !IsWindow(state.window)) {
        state.input_install_error = ERROR_INVALID_WINDOW_HANDLE;
        return false;
    }
    SetLastError(ERROR_SUCCESS);
    const LONG_PTR previous = SetWindowLongPtrW(
        state.window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(EmbeddedWindowProc));
    if (previous == 0) {
        const DWORD error = GetLastError();
        state.input_install_error = error == ERROR_SUCCESS ? ERROR_NOT_SUPPORTED : error;
        if (error != ERROR_SUCCESS) {
            // The exchange was refused, so the game still owns its procedure and
            // there is nothing to undo.
            return false;
        }
        // The exchange went through but produced no forwarding target. Leaving
        // this procedure installed would route every game message to
        // DefWindowProc and the window would stop responding, so put the
        // window back the only way still available and report the failure.
        if (GetWindowLongPtrW(state.window, GWLP_WNDPROC) ==
            reinterpret_cast<LONG_PTR>(EmbeddedWindowProc)) {
            SetLastError(ERROR_SUCCESS);
            static_cast<void>(SetWindowLongPtrW(state.window, GWLP_WNDPROC, previous));
        }
        return false;
    }
    state.original_window_proc = reinterpret_cast<WNDPROC>(previous);
    state.input_installed = true;
    return true;
}

void RestoreEmbeddedInput(EmbeddedState& state) noexcept {
    try {
        std::scoped_lock lock(state.input_mailbox.mutex);
        ClearInputMailbox(state.input_mailbox, cabbird::InputResetReason::FocusLost);
    } catch (...) {
    }
    state.input_installed = false;
    if (state.original_window_proc == nullptr || !IsWindow(state.window)) {
        state.original_window_proc = nullptr;
        return;
    }
    const auto current = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(state.window, GWLP_WNDPROC));
    if (current == EmbeddedWindowProc) {
        SetWindowLongPtrW(
            state.window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(state.original_window_proc));
    }
    state.original_window_proc = nullptr;
}

}  // namespace cabbird::embedded
