#include "embedded_host_internal.hpp"
#include "cabbird/unity_services.hpp"
#include "cabbird/host_ui_service.hpp"
#include "cabbird/platform_ui_input_policy.hpp"
#include "cabbird/cabbird_ui_theme.hpp"
#include "cabbird/liquid_glass.hpp"
#include "cabbird/structured_logger.hpp"

#include "embedded_ui_resource_render_backend.hpp"

#include <imgui.h>
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>

#include <array>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <sstream>
#include <utility>

namespace cabbird::embedded {
namespace {

// Says why the overlay is not on screen.
//
// Embedded start-up used to be entirely silent: a dozen separate conditions
// could each abandon the frame with a bare `return`, so a user whose overlay
// never appeared had nothing to go on and neither did anyone reading a bug
// report. Every abandoned start-up now names its reason exactly once per
// reason, which keeps a per-frame path from turning into a log flood while
// still surfacing the first cause and any later change of cause.
void ReportEmbeddedGate(
        EmbeddedState& state, const char* reason, const std::string& detail = {},
        const char* prefix = "embedded overlay not started: ") noexcept {
    try {
        const std::string key = std::string(reason) + '|' + detail;
        if (state.reported_gates.contains(key)) return;
        std::string message = std::string(prefix) + reason;
        if (!detail.empty()) message += " (" + detail + ")";
        {
            // The Worker swaps the queue under this lock, then opens/writes
            // the log outside it. A busy queue simply retries next frame.
            std::unique_lock lock(state.diagnostic_mutex, std::try_to_lock);
            if (!lock.owns_lock()) return;
            state.pending_diagnostics.push_back(message);
            state.reported_gates.insert(key);
        }
        if (state.diagnostics.logger != nullptr) {
            cabbird::LogDetails details;
            details.thread_domain = cabbird::LogThreadDomain::Render;
            details.event_id = "embedded.gate";
            static_cast<void>(state.diagnostics.logger->Log(
                cabbird::LogLevel::Warning, "embedded-renderer", message, std::move(details)));
        }
    } catch (...) {
    }
}

void CaptureImGuiSettings(EmbeddedState& state) noexcept {
    if (state.imgui_context == nullptr) return;
    try {
        std::size_t size{};
        const char* const data = ImGui::SaveIniSettingsToMemory(&size);
        const auto previous = state.imgui_ini_snapshot.load(std::memory_order_acquire);
        if (previous == nullptr || std::string_view(*previous) != std::string_view(data, size)) {
            state.imgui_ini_snapshot.store(
                std::make_shared<const std::string>(data, size), std::memory_order_release);
        }
        ImGui::GetIO().WantSaveIniSettings = false;
    } catch (...) {
        // Leave a retry requested if allocation fails; never replace the last
        // good preference snapshot with an incomplete one.
        ImGui::GetIO().WantSaveIniSettings = true;
    }
}

// Drives the overlay from polled device state.
//
// Reconcile buttons even with a window hook: raw-input games can suppress
// legacy mouse messages, and another window hook may consume them before ours.
// Messages still retain short clicks and scrolling between Render frames.
void FeedPolledInput(const EmbeddedState& state) noexcept {
    if (state.window == nullptr) return;
    ImGuiIO& io = ImGui::GetIO();
    POINT cursor{};
    if (GetCursorPos(&cursor) && ScreenToClient(state.window, &cursor)) {
        io.AddMousePosEvent(static_cast<float>(cursor.x), static_cast<float>(cursor.y));
    }
    const bool foreground = GetForegroundWindow() == state.window;
    io.AddFocusEvent(foreground);
    if (!foreground) return;
    struct PolledButton {
        int virtual_key;
        int imgui_button;
    };
    static constexpr std::array<PolledButton, 5> buttons{{
        {VK_LBUTTON, 0}, {VK_RBUTTON, 1}, {VK_MBUTTON, 2},
        {VK_XBUTTON1, 3}, {VK_XBUTTON2, 4}}};
    for (const PolledButton& button : buttons) {
        const bool down = (GetAsyncKeyState(button.virtual_key) & 0x8000) != 0;
        io.AddMouseButtonEvent(button.imgui_button, down);
    }
}

std::string LastErrorDetail(const char* label, unsigned long error) {
    return std::string(label) + "=" + std::to_string(error);
}


class PerformanceTimer final {
public:
    PerformanceTimer(
        EmbeddedPerformanceProbe& probe,
        const EmbeddedPerformanceStage stage,
        const bool active) noexcept
        : probe_(active ? &probe : nullptr), stage_(stage),
          started_(active ? std::chrono::steady_clock::now()
                          : std::chrono::steady_clock::time_point{}) {}

    ~PerformanceTimer() { Stop(); }

    PerformanceTimer(const PerformanceTimer&) = delete;
    PerformanceTimer& operator=(const PerformanceTimer&) = delete;

    void Stop() noexcept {
        if (probe_ == nullptr) return;
        probe_->Record(stage_, std::chrono::steady_clock::now() - started_);
        probe_ = nullptr;
    }

private:
    EmbeddedPerformanceProbe* probe_{};
    EmbeddedPerformanceStage stage_{};
    std::chrono::steady_clock::time_point started_{};
};



float HostDpiScale(const HWND window) noexcept {
    if (window == nullptr || !IsWindow(window)) return 0.0F;
    const UINT dpi = GetDpiForWindow(window);
    return dpi == 0 ? 0.0F : static_cast<float>(dpi) / 96.0F;
}

void SynchronizeHostFontScale(EmbeddedState& state) noexcept {
    if (state.plugins == nullptr) return;
    const float scale = HostDpiScale(state.window);
    if (scale > 0.0F) {
        static_cast<void>(state.plugins->UiResources().SetHostFontScale(scale));
    }
}


constexpr UINT kPixelProbeWidth = 32;
constexpr UINT kPixelProbeHeight = 32;
constexpr UINT64 kMaximumPixelProbeBytes = 1024ULL * 1024ULL;
constexpr std::uint32_t kPixelProbeRetryFrames = 30;

std::uint64_t CaptureGeneration(const EmbeddedState& state) noexcept {
    if (!state.diagnostics.capture_generation) return 0;
    try {
        return state.diagnostics.capture_generation();
    } catch (...) {
        return 0;
    }
}

void NotifyRenderThread(
    const EmbeddedState& state, std::uint64_t capture_generation) noexcept {
    if (!state.diagnostics.render) return;
    try {
        state.diagnostics.render(capture_generation, GetCurrentThreadId());
    } catch (...) {
    }
}
















bool InvalidatePluginUiDevice(EmbeddedState& state) noexcept {
    if (!state.plugin_ui_device_active) return true;
    std::unique_lock plugin_lock(*state.plugin_mutex, std::try_to_lock);
    if (!plugin_lock.owns_lock()) return false;
    if (state.plugins != nullptr) state.plugins->OnUiDeviceLost();
    state.plugin_ui_device_active = false;
    return true;
}

bool RebuildPluginUiDevice(EmbeddedState& state) noexcept {
    if (!state.platform_ui_initialized) return true;
    std::unique_lock plugin_lock(*state.plugin_mutex, std::try_to_lock);
    if (!plugin_lock.owns_lock() || state.plugins == nullptr) return false;
    // Keep the flag set on an acknowledgement failure so ReleaseGraphics can
    // invalidate the generation before destroying the backend objects.
    state.plugin_ui_device_active = true;
    return state.plugins->OnUiDeviceRebuilt();
}




void UpdateMenuCursor(EmbeddedState& state, bool active) {
    ImGuiIO& io = ImGui::GetIO();
    io.MouseDrawCursor = active;
    if (active) {
        io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
    } else {
        io.ConfigFlags |= ImGuiConfigFlags_NoMouse;
    }
    if (active) {
        if (!state.menu_cursor_active) {
            io.ClearEventsQueue();
            io.ClearInputMouse();
            state.previous_capture = GetCapture();
            state.cursor_clip_saved = GetClipCursor(&state.previous_cursor_clip) != FALSE;
            ReleaseCapture();
            state.menu_cursor_active = true;
        }
        ClipCursor(nullptr);
        return;
    }
    if (!state.menu_cursor_active) return;
    io.ClearEventsQueue();
    io.ClearInputKeys();
    io.ClearInputMouse();
    if (state.cursor_clip_saved) ClipCursor(&state.previous_cursor_clip);
    if (state.previous_capture != nullptr && IsWindow(state.previous_capture)) {
        SetCapture(state.previous_capture);
    }
    state.previous_capture = nullptr;
    state.cursor_clip_saved = false;
    state.menu_cursor_active = false;
    // The game owns the native cursor once menu capture ends. Synthesizing a
    // cursor message here races its WndProc and causes visible flicker.
}

constexpr LONG kMinimumOutputWidth = 640;
constexpr LONG kMinimumOutputHeight = 360;

std::uint64_t SwapChainArea(const DXGI_SWAP_CHAIN_DESC& description) {
    RECT rectangle{};
    if (description.OutputWindow == nullptr ||
        !IsWindowVisible(description.OutputWindow) ||
        !GetClientRect(description.OutputWindow, &rectangle)) return 0;
    const auto width = (std::max)(0L, rectangle.right - rectangle.left);
    const auto height = (std::max)(0L, rectangle.bottom - rectangle.top);
    DWORD output_process{};
    GetWindowThreadProcessId(description.OutputWindow, &output_process);
    if (output_process != GetCurrentProcessId() ||
        width < kMinimumOutputWidth || height < kMinimumOutputHeight) return 0;
    return static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
}

// The caller has already established that this is a different chain.
bool PreferSwapChain(
    const EmbeddedState& state, const DXGI_SWAP_CHAIN_DESC& description,
    const std::uint64_t candidate_area) {
    if (state.window == nullptr || !IsWindow(state.window) || !IsWindowVisible(state.window)) return true;
    if (candidate_area > state.selected_area + state.selected_area / 4) return true;
    // A replacement chain for the same HWND need not be larger. Keeping the
    // retired chain leaves the startup modal invisible while input stays gated.
    // Wait for the selected chain to stop presenting so concurrent proxy chains
    // do not repeatedly replace a live renderer.
    constexpr auto kSourceIdleTimeout = std::chrono::milliseconds(250);
    return std::chrono::steady_clock::now() - state.last_source_present >= kSourceIdleTimeout &&
        description.OutputWindow == state.window;
}

// Names the graphics API behind a swap chain.
//
// The Present hook lives in DXGI, which every Direct3D version shares, so it
// fires for a D3D11 swap chain exactly as it does for a D3D12 one. Everything
// downstream of it here is D3D12 only. When the device query fails there is no
// way to tell "wrong API" from "device query failed" without asking, so ask.
std::string DescribeSwapChainApi(IDXGISwapChain* swap_chain) {
    if (swap_chain == nullptr) return "swapChain=null";
    std::string description = "api=";
    void* probe{};
    const auto query = [&](const IID& id) {
        probe = nullptr;
        return SUCCEEDED(swap_chain->GetDevice(id, &probe)) && probe != nullptr;
    };
    if (query(IID{0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}})) {
        // ID3D11Device, spelled out so this file does not have to pull in d3d11.h.
        description += "d3d11";
    } else if (query(IID{0x9b7e4c0f, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}})) {
        // ID3D10Device1.
        description += "d3d10";
    } else {
        description += "unknown";
    }
    if (probe != nullptr) static_cast<IUnknown*>(probe)->Release();
    DXGI_SWAP_CHAIN_DESC layout{};
    if (SUCCEEDED(swap_chain->GetDesc(&layout))) {
        description += " buffers=" + std::to_string(layout.BufferCount) +
            " format=" + std::to_string(static_cast<int>(layout.BufferDesc.Format)) +
            " windowed=" + std::to_string(layout.Windowed ? 1 : 0);
    }
    return description;
}

bool CompleteGraphicsInitialization(EmbeddedState& state);


// Everything after the device objects exist, which is identical whichever
// Direct3D version owns the back buffer. The resource backend serves both, so
// plugin fonts and icons work the same way on each.
bool CompleteGraphicsInitialization(EmbeddedState& state) {
    if (!InstallEmbeddedInput(state)) {
        // Losing the window procedure costs interactivity, not the overlay.
        // Tearing the renderer down here is what turned a recoverable input
        // problem into a completely dead platform: no UI service reaches the
        // plugins, so nothing renders and the hotkey never runs either.
        ReportEmbeddedGate(
            state, "window procedure could not be hooked; overlay stays visible but "
            "will not accept mouse or keyboard",
            LastErrorDetail("error", state.input_install_error));
    }
    {
        std::scoped_lock plugin_lock(*state.plugin_mutex);
        if (!state.lifecycle_invoker_bound) {
            const auto lifecycle_invoke = state.diagnostics.lifecycle_invoke;
            const auto lifecycle_post = state.diagnostics.lifecycle_post;
            const auto plugin_mutex = state.plugin_mutex;
            auto* const plugins = state.plugins;
            state.diagnostics.lifecycle_invoke = [lifecycle_invoke, plugin_mutex, plugins](
                std::function<void()> operation) -> std::uint32_t {
                auto guarded = [plugin_mutex, plugins, operation = std::move(operation)]() mutable {
                    plugins->RunLifecycleOperation(*plugin_mutex, std::move(operation));
                };
                if (lifecycle_invoke) return lifecycle_invoke(std::move(guarded));
                try {
                    guarded();
                    return ERROR_SUCCESS;
                } catch (...) {
                    return ERROR_UNHANDLED_EXCEPTION;
                }
            };
            state.diagnostics.lifecycle_post = [
                lifecycle_post, lifecycle_invoke, plugin_mutex, plugins](
                std::function<void()> operation) -> std::uint32_t {
                auto guarded = [plugin_mutex, plugins, operation = std::move(operation)]() mutable {
                    plugins->RunLifecycleOperation(*plugin_mutex, std::move(operation));
                };
                if (lifecycle_post) return lifecycle_post(std::move(guarded));
                if (lifecycle_invoke) return lifecycle_invoke(std::move(guarded));
                try {
                    guarded();
                    return ERROR_SUCCESS;
                } catch (...) {
                    return ERROR_UNHANDLED_EXCEPTION;
                }
            };
            state.lifecycle_invoker_bound = true;
        }
    }
    const auto plugin_owner = state.plugin_owner.lock();
    if (plugin_owner == nullptr ||
        !InitializePlatformUi(*state.plugins, state.diagnostics, plugin_owner)) {
        // A quarantined owner still references the previous generation. Do
        // not mark this context as initialized or publish a second UI owner.
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    {
        std::scoped_lock plugin_lock(*state.plugin_mutex);
        state.plugins->SetImGuiContext(ImGui::GetCurrentContext());
    }
    state.platform_ui_initialized = true;
    if (!state.ui_services.Publish(EmbeddedUiServiceTable())) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    const auto resource_backend = CreateEmbeddedUiResourceRenderBackend(state);
    if (resource_backend == nullptr) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    bool ui_device_rebuilt{};
    {
        std::scoped_lock plugin_lock(*state.plugin_mutex);
        SynchronizeHostFontScale(state);
        state.plugins->SetUiResourceRenderBackend(resource_backend);
        state.plugins->SetUiService(EmbeddedUiServiceTable());
        // The PluginManager owns logical font/texture generations. Do not
        // expose a fresh renderer generation until it has acknowledged the
        // current device generation.
        state.plugin_ui_device_active = true;
        ui_device_rebuilt = state.plugins->OnUiDeviceRebuilt();
    }
    if (!ui_device_rebuilt) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    state.renderer = RendererLifecycle::Ready;
    std::ostringstream message;
    message << "embedded=1 hwnd=" << state.window
            << " ui_generation="
            << state.ui_services.Query().generation;
    if (state.diagnostics.logger != nullptr) {
        cabbird::LogDetails details;
        details.thread_domain = cabbird::LogThreadDomain::Render;
        details.event_id = "render.embedded_ready";
        static_cast<void>(state.diagnostics.logger->Log(
            cabbird::LogLevel::Info, "render", message.str(), std::move(details)));
    }
    // Also written to the plain platform log, which is where every abandoned
    // start-up above reports, so a successful one is visible in the same place.
    {
        std::ostringstream ready;
        ready << "api=" << (state.render_api == EmbeddedRenderApi::D3D11 ? "d3d11" : "d3d12")
              << " hwnd=0x" << std::hex << reinterpret_cast<std::uintptr_t>(state.window)
              << std::dec << " toggleKey=" << state.config.platform_toggle_key
              << " inputHooked=" << (state.input_installed ? 1 : 0)
              << " contextProtected=1";
        ReportEmbeddedGate(state, "ready", ready.str(), "embedded overlay: ");
    }
    return true;
}

// Binds a render target view to back buffer zero.
//
// Split out because the view has to be dropped before ResizeBuffers and rebuilt
// afterwards; holding a reference to a back buffer is what makes a resize fail.
bool CreateD3D11RenderTarget(EmbeddedState& state) {
    if (state.d3d11_device == nullptr || state.source_swap_chain == nullptr) return false;
    return state.d3d11_render_target.Update(state.d3d11_device, state.source_swap_chain);
}

bool HasOverlayDrawCommands(const ImDrawData* data) noexcept {
    return data != nullptr && data->CmdListsCount > 0 &&
        data->DisplaySize.x > 0.0f && data->DisplaySize.y > 0.0f;
}

void ReleaseD3D11RenderTarget(EmbeddedState& state) noexcept {
    state.d3d11_render_target.Reset();
}

void SelectSwapChain(EmbeddedState& state, IDXGISwapChain* const swap_chain) noexcept {
    void* const* const bridge = g_bridge_vtable.load(std::memory_order_acquire);
    state.source_swap_chain_owned = bridge == nullptr ||
        *reinterpret_cast<void* const* const*>(swap_chain) != bridge;
    if (state.source_swap_chain_owned) swap_chain->AddRef();
    state.source_swap_chain = swap_chain;
}

// Takes the state's reference, if it holds one.
Microsoft::WRL::ComPtr<IDXGISwapChain> RetireSwapChain(EmbeddedState& state) noexcept {
    Microsoft::WRL::ComPtr<IDXGISwapChain> retired;
    auto* const swap_chain = std::exchange(state.source_swap_chain, nullptr);
    if (std::exchange(state.source_swap_chain_owned, false)) retired.Attach(swap_chain);
    return retired;
}

// A chain that replaced a borrowed one can be allocated at the same address.
// `device` is the one the chain belongs to now.
bool BorrowedSourceChanged(const EmbeddedState& state, ID3D11Device* const device) {
    if (state.source_swap_chain_owned || state.source_swap_chain == nullptr) return false;
    DXGI_SWAP_CHAIN_DESC description{};
    if (FAILED(state.source_swap_chain->GetDesc(&description)) ||
        description.OutputWindow != state.window) return true;
    if (device == nullptr || state.d3d11_device == nullptr) return true;
    if (device == state.d3d11_device) return false;
    Microsoft::WRL::ComPtr<IUnknown> current;
    Microsoft::WRL::ComPtr<IUnknown> selected;
    return FAILED(device->QueryInterface(IID_PPV_ARGS(&current))) ||
        FAILED(state.d3d11_device->QueryInterface(IID_PPV_ARGS(&selected))) ||
        current != selected;
}

enum class SwapChainRetargetResult { Rejected, Rebuild, Retargeted };

struct SwapChainTarget final {
    DXGI_SWAP_CHAIN_DESC description{};
    std::uint64_t area{};
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    EmbeddedD3D11RenderTarget render_target;
};

bool PrepareSwapChainTarget(
    EmbeddedState& state, IDXGISwapChain* candidate, SwapChainTarget& target) {
    if (target.description.BufferCount == 0 || target.area == 0) {
        ReportEmbeddedGate(state, "swap chain buffers or output window rejected", {}, "embedded overlay: ");
        return false;
    }
    if (FAILED(candidate->GetDevice(IID_PPV_ARGS(&target.device))) || target.device == nullptr) {
        ReportEmbeddedGate(state, "swap chain D3D11 device unavailable", {}, "embedded overlay: ");
        return false;
    }
    // Reject a bad candidate before tearing down a working renderer, including
    // candidates that would otherwise require a device/window rebuild.
    if (!target.render_target.Update(target.device.Get(), candidate)) {
        ReportEmbeddedGate(state, "swap chain render target unavailable", {}, "embedded overlay: ");
        return false;
    }
    return true;
}

SwapChainRetargetResult RetargetSwapChain(
    EmbeddedState& state, IDXGISwapChain* candidate, SwapChainTarget& target,
    Microsoft::WRL::ComPtr<IDXGISwapChain>& retired_source) {
    if (!PrepareSwapChainTarget(state, candidate, target)) return SwapChainRetargetResult::Rejected;
    Microsoft::WRL::ComPtr<IUnknown> current_identity;
    Microsoft::WRL::ComPtr<IUnknown> candidate_identity;
    if (state.d3d11_device == nullptr || target.description.OutputWindow != state.window ||
        FAILED(state.d3d11_device->QueryInterface(IID_PPV_ARGS(&current_identity))) ||
        FAILED(target.device.As(&candidate_identity)) || current_identity != candidate_identity) {
        return SwapChainRetargetResult::Rebuild;
    }
    // The window and device still own all UI resources. Rebind only the target
    // so accepting/reading the notice survives an ordinary chain replacement.
    target.render_target.Reset();
    ReleaseD3D11RenderTarget(state);
    retired_source = RetireSwapChain(state);
    SelectSwapChain(state, candidate);
    state.render_target_format = target.description.BufferDesc.Format;
    state.selected_area = target.area;
    // The completed draw data still owns this UI generation. Replay checks the
    // new buffer dimensions and keeps the notice visible while plugins are busy.
    return SwapChainRetargetResult::Retargeted;
}

// Brings the overlay up on a swap chain owned by a D3D11 device.
//
// Far smaller than the D3D12 path because the immediate context is the entire
// submission model: no command queue to capture, no allocators, no fences, no
// resource barriers, and one render target view instead of a descriptor heap.
bool InitializeGraphicsD3D11(
    EmbeddedState& state, IDXGISwapChain* swap_chain, SwapChainTarget* prepared_target) {
    if (state.plugins == nullptr || state.quarantined_plugin_owner != nullptr ||
        PlatformUiQuarantined(state.plugins)) {
        ReportEmbeddedGate(state, "plugin host unavailable or quarantined");
        return false;
    }
    SwapChainTarget local_target;
    if (prepared_target == nullptr) {
        if (FAILED(swap_chain->GetDesc(&local_target.description))) {
            ReportEmbeddedGate(state, "swap chain description unavailable", DescribeSwapChainApi(swap_chain));
            return false;
        }
        local_target.area = SwapChainArea(local_target.description);
        if (!PrepareSwapChainTarget(state, swap_chain, local_target)) return false;
        prepared_target = &local_target;
    }
    if (state.platform_ui_initialized && !ReleaseGraphics(state, RendererLifecycle::Cold)) {
        return false;
    }
    state.renderer = RendererLifecycle::Discovering;
    const auto& description = prepared_target->description;
    ID3D11Device* const device = prepared_target->device.Get();
    device->AddRef();
    state.d3d11_device = device;
    device->GetImmediateContext(&state.d3d11_context);
    SelectSwapChain(state, swap_chain);
    state.window = description.OutputWindow;
    state.render_target_format = description.BufferDesc.Format;
    state.selected_area = prepared_target->area;
    if (state.d3d11_context == nullptr) {
        ReportEmbeddedGate(state, "could not acquire the D3D11 immediate context");
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    state.d3d11_context_protection =
        std::make_shared<EmbeddedD3D11ContextProtection>(state.d3d11_context);
    if (!state.d3d11_context_protection->Available()) {
        ReportEmbeddedGate(state, "D3D11 immediate context does not support multithread protection");
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    const EmbeddedD3D11ContextProtection::Lock context_lock(state.d3d11_context_protection);
    // Candidate validation already acquired a view; consume that probe once.
    prepared_target->render_target.Reset();
    IMGUI_CHECKVERSION();
    state.imgui_context = ImGui::CreateContext();
    if (state.imgui_context == nullptr) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    if (!ConfigureCabbirdUiFontAtlasFromMemory(state.root)) {
        ReportEmbeddedGate(state, "prepared UI font sources incomplete", {},
            "embedded overlay degraded: ");
    }
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    const auto ini = state.imgui_ini_snapshot.load(std::memory_order_acquire);
    if (ini != nullptr && !ini->empty()) {
        ImGui::LoadIniSettingsFromMemory(ini->data(), ini->size());
    }
    if (!ImGui_ImplWin32_Init(state.window)) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    state.win32_initialized = true;
    if (!ImGui_ImplDX11_Init(state.d3d11_device, state.d3d11_context)) {
        static_cast<void>(ReleaseGraphics(state, RendererLifecycle::DeviceLost));
        return false;
    }
    state.dx11_initialized = true;
    // A failed material backend keeps the solid, readable UI fallback.
    static_cast<void>(cabbird::glass::InitializeRenderer(
        state.d3d11_device, state.d3d11_context));
    state.render_api = EmbeddedRenderApi::D3D11;
    return CompleteGraphicsInitialization(state);
}

bool InitializeGraphics(
    EmbeddedState& state, IDXGISwapChain* swap_chain, SwapChainTarget* prepared_target) {
    if (swap_chain == nullptr) return false;
    // Anomaly settled the backend by asking the swap chain for its device and dispatching on
    // the answer.  This build carries only the Direct3D11 path, so
    // what is left of that branch is the answer the D3D11 title always produced.
    return InitializeGraphicsD3D11(state, swap_chain, prepared_target);
}


}  // namespace

bool ReleaseGraphics(
    EmbeddedState& state, RendererLifecycle final_state, bool force_release) {
    state.completed_ui_frame = false;
    state.imgui_frame_skipped.store(false, std::memory_order_release);
    state.last_source_present = {};
    state.renderer = final_state;
    if (state.imgui_context != nullptr &&
        ImGui::GetCurrentContext() != state.imgui_context) {
        // The renderer must never shut down a context owned by another
        // generation or host. Leave this generation retained for its render
        // owner to finish the handoff.
        return false;
    }
        if (state.imgui_context != nullptr) UpdateMenuCursor(state, false);
        state.ui_services.Withdraw(EmbeddedUiServiceTable());
    if (state.platform_ui_initialized) {
        // Teardown may need to drain a lifecycle callback which itself takes
        // the plugin mutex. Do this before taking that mutex here.
        if (force_release) {
            // The bounded stop path must establish quarantine before the
            // ImGui context is destroyed. If another owner transition is in
            // progress, leave this generation intact for its completion.
            if (!QuarantinePlatformUi(std::chrono::milliseconds(100))) return false;
        } else if (!ShutdownPlatformUi()) {
            return false;
        }
        state.platform_ui_initialized = false;
    }
    if (state.plugins != nullptr && PlatformUiQuarantined(state.plugins)) {
        return false;
    }
    {
        std::unique_lock plugin_lock(*state.plugin_mutex, std::try_to_lock);
        if (!plugin_lock.owns_lock()) return false;
        if (state.plugin_ui_device_active) {
            if (state.plugins != nullptr) state.plugins->OnUiDeviceLost();
            state.plugin_ui_device_active = false;
        }
        if (state.plugins != nullptr) {
            state.plugins->SetUiResourceRenderBackend({});
            state.plugins->SetUiService(nullptr);
            state.plugins->SetImGuiContext(nullptr);
        }
    }
    RestoreEmbeddedInput(state);
    cabbird::glass::ShutdownRenderer();
    if (state.dx11_initialized) {
        ImGui_ImplDX11_Shutdown();
        state.dx11_initialized = false;
    }
    if (state.win32_initialized) {
        ImGui_ImplWin32_Shutdown();
        state.win32_initialized = false;
    }
    if (state.imgui_context != nullptr) {
        CaptureImGuiSettings(state);
        ImGui::DestroyContext(state.imgui_context);
        state.imgui_context = nullptr;
    }
    ReleaseD3D11RenderTarget(state);
    state.d3d11_context_protection.reset();
    Release(state.d3d11_context);
    Release(state.d3d11_device);
    state.render_api = EmbeddedRenderApi::None;
    Release(state.swap_chain);
    RetireSwapChain(state).Reset();
    state.window = nullptr;
    state.render_target_format = DXGI_FORMAT_UNKNOWN;
    state.selected_area = 0;
    return true;
}

void RenderEmbedded(IDXGISwapChain* swap_chain, UINT flags) {
    auto* state = g_state.load(std::memory_order_acquire);
    if (state == nullptr || swap_chain == nullptr || (flags & DXGI_PRESENT_TEST) != 0) return;
    // Like retired_source below, released after every lock.
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    if (g_bridge_vtable.load(std::memory_order_acquire) != nullptr) {
        // OptiScaler presents its D3D12 output too, possibly from its own thread.
        // It can never be drawn on, so it must not compete for the render lock.
        if (FAILED(swap_chain->GetDevice(IID_PPV_ARGS(&device)))) return;
    }
    const bool sampled = state->performance.SampleRender();
    PerformanceTimer total_timer(
        state->performance, EmbeddedPerformanceStage::RenderTotal, sampled);
    // A proxy's final Release can reenter Resize hooks. Keep it alive until
    // every render/context/plugin lock in the inner scope has been released.
    Microsoft::WRL::ComPtr<IDXGISwapChain> retired_source;
    {
    const auto lock_started = sampled ? std::chrono::steady_clock::now()
                                      : std::chrono::steady_clock::time_point{};
    // A concurrent resize/teardown owns this frame. Let DXGI present the game
    // immediately rather than waiting for the overlay's lifecycle work.
    std::unique_lock render_lock(state->render_mutex, std::try_to_lock);
    if (!render_lock.owns_lock()) return;
    if (sampled) {
        state->performance.Record(
            EmbeddedPerformanceStage::RenderLockWait,
            std::chrono::steady_clock::now() - lock_started);
    }
    PerformanceTimer setup_timer(
        state->performance, EmbeddedPerformanceStage::RenderSetup, sampled);
    const RendererLifecycle lifecycle = state->renderer.load();
    if (lifecycle == RendererLifecycle::ResizePending ||
        lifecycle == RendererLifecycle::Stopping || lifecycle == RendererLifecycle::Stopped) return;
    SwapChainTarget target;
    SwapChainTarget* prepared_target{};
    if (lifecycle == RendererLifecycle::Ready && state->source_swap_chain != swap_chain) {
        if (FAILED(swap_chain->GetDesc(&target.description))) return;
        target.area = SwapChainArea(target.description);
        if (!PreferSwapChain(*state, target.description, target.area)) return;
        IDXGISwapChain* const previous_source = state->source_swap_chain;
        const auto result = RetargetSwapChain(
            *state, swap_chain, target, retired_source);
        if (result == SwapChainRetargetResult::Rejected) return;
        std::ostringstream transition;
        transition << "from=0x" << std::hex << reinterpret_cast<std::uintptr_t>(previous_source)
                   << " to=0x" << reinterpret_cast<std::uintptr_t>(swap_chain)
                   << std::dec << " area=" << target.area;
        ReportEmbeddedGate(*state,
            result == SwapChainRetargetResult::Retargeted
                ? "swap chain retargeted" : "swap chain rebuild required",
            transition.str(), "embedded overlay: ");
        if (result == SwapChainRetargetResult::Rebuild) {
            // Retain this reference even if teardown is deferred: the old
            // generation still owns its resources until its callbacks drain.
            if (state->source_swap_chain_owned) retired_source = state->source_swap_chain;
            if (!ReleaseGraphics(*state, RendererLifecycle::Cold)) return;
            prepared_target = &target;
        }
    } else if (lifecycle == RendererLifecycle::Ready && BorrowedSourceChanged(*state, device.Get())) {
        if (!ReleaseGraphics(*state, RendererLifecycle::Cold)) return;
    }
    if (state->renderer.load() != RendererLifecycle::Ready) {
        if (state->source_swap_chain_owned && state->source_swap_chain != swap_chain &&
            retired_source == nullptr) {
            retired_source = state->source_swap_chain;
        }
        if (!InitializeGraphics(*state, swap_chain, prepared_target)) return;
    }
    if (state->source_swap_chain != swap_chain) return;
    const EmbeddedD3D11ContextProtection::Lock context_lock(state->d3d11_context_protection);

    // One lease covers resource preparation and drawing. When Game/Lifecycle
    // owns the gate, retain the completed UI instead of presenting a bare game
    // frame. No plugin callback, atlas rebuild or resource collection runs in
    // that path; their draw resources remain owned by this Render generation.
    const auto prepare_lock_started = sampled ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
    std::unique_lock plugin_frame_lock(*state->plugin_mutex, std::try_to_lock);
    if (state->plugins == nullptr) return;
    if (!plugin_frame_lock.owns_lock()) {
        if (!state->completed_ui_frame ||
            ImGui::GetCurrentContext() != state->imgui_context ||
            state->d3d11_context == nullptr) return;
        ImDrawData* const data = ImGui::GetDrawData();
        if (!HasOverlayDrawCommands(data)) return;
        if (!CreateD3D11RenderTarget(*state) || state->d3d11_render_target.Get() == nullptr) {
            ReleaseD3D11RenderTarget(*state);
            return;
        }
        ID3D11Resource* resource{};
        state->d3d11_render_target.Get()->GetResource(&resource);
        ID3D11Texture2D* texture{};
        const HRESULT queried = resource->QueryInterface(IID_PPV_ARGS(&texture));
        resource->Release();
        if (FAILED(queried)) {
            ReleaseD3D11RenderTarget(*state);
            return;
        }
        D3D11_TEXTURE2D_DESC target{};
        texture->GetDesc(&target);
        texture->Release();
        if (data->DisplaySize.x * data->FramebufferScale.x != target.Width ||
            data->DisplaySize.y * data->FramebufferScale.y != target.Height) {
            ReleaseD3D11RenderTarget(*state);
            return;
        }
        // Glass callbacks and their deque payloads belong to this completed
        // ImGui frame. Captures still read the current game's backbuffer.
        cabbird::glass::RenderDrawData(state->d3d11_context, data,
            state->d3d11_render_target.Get());
        ReleaseD3D11RenderTarget(*state);
        state->last_source_present = std::chrono::steady_clock::now();
        return;
    }
    // Preparation can retire textures or rebuild the atlas used by the old
    // draw data. It is no longer eligible for submission after this point.
    state->completed_ui_frame = false;
    if (sampled) {
        state->performance.Record(EmbeddedPerformanceStage::RenderPrepareLockWait,
            std::chrono::steady_clock::now() - prepare_lock_started);
    }

    unsigned toggle_key = state->config.platform_toggle_key;
    unsigned hide_all_key = state->config.platform_hide_all_key;
    if (state->diagnostics.settings_snapshot) {
        const auto settings = state->diagnostics.settings_snapshot();
        if (settings.ready) {
            toggle_key = settings.values.input_menu_toggle;
            hide_all_key = settings.values.input_hide_all_toggle;
        }
    }
    const auto hotkeys = ConsumeEmbeddedMenuHotkeys(
        *state, toggle_key, hide_all_key, PlatformUiCapturingHotkey());
    if (hotkeys.toggle_hide_all) {
        cabbird::SetHostUiAllHidden(!cabbird::HostUiAllHidden());
    }
    if (hotkeys.toggle_menu) {
        const bool expanding = cabbird::HostUiMenusCollapsed();
        cabbird::SetHostUiMenusCollapsed(!expanding);
        // The shell's own close button marks the management window closed, and
        // that state is persisted. Collapsing is not the same as closing, so a
        // hotkey that only flipped the collapse flag could never bring a closed
        // shell back -- not in that session and not in any later one, because
        // start-up reads the persisted state and collapses again. Reopening here
        // is what makes the hotkey a way back in.
        if (expanding) static_cast<void>(RevealPlatformUi());
    }
    static_cast<void>(ApplyHostUiManagementExpansionRequest());

    // D3D11 submits through the immediate context, so none of the back buffer
    // index, fence wait, allocator reset or pixel probe below applies to it.
    std::uint64_t capture_generation{};
    bool probing = false;
    setup_timer.Stop();


    PerformanceTimer ui_timer(
        state->performance, EmbeddedPerformanceStage::RenderUi, sampled);
    const bool skip_imgui_frame = !probing && cabbird::HostUiAllHidden() &&
        !state->plugins->HasHiddenRenderWork();
    if (skip_imgui_frame) {
        state->imgui_frame_skipped.store(true, std::memory_order_release);
        if (state->menu_cursor_active) UpdateMenuCursor(*state, false);
        auto phase_started = sampled ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
        const bool input_frame_published = PublishEmbeddedInputFrame(*state);
        if (sampled) {
            const auto phase_completed = std::chrono::steady_clock::now();
            state->performance.Record(
                EmbeddedPerformanceStage::RenderInput,
                phase_completed - phase_started);
            phase_started = phase_completed;
        }
        if (input_frame_published) PublishEmbeddedUiCapture(*state);
        if (sampled) {
            state->performance.Record(
                EmbeddedPerformanceStage::RenderCapture,
                std::chrono::steady_clock::now() - phase_started);
        }
        plugin_frame_lock.unlock();
        NotifyRenderThread(*state, capture_generation);
        ui_timer.Stop();
    } else {
    {
        const auto prepare_started = sampled ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
        SynchronizeHostFontScale(*state);
        state->plugins->PrepareUiResources();
        PreparePlatformUiResources();
        if (sampled) {
            state->performance.Record(
                EmbeddedPerformanceStage::RenderPrepareLocked,
                std::chrono::steady_clock::now() - prepare_started);
        }
    }
    // Include staged plugin fonts before a first default-atlas upload.
    ImGui_ImplDX11_NewFrame();
    // The GPU atlas is resident now. Keep its font sources for device recovery,
    // but release the Alpha8 and RGBA32 CPU raster copies between rebuilds.
    ImFontAtlas* const atlas = ImGui::GetIO().Fonts;
    if (atlas != nullptr && atlas->TexID != ImTextureID{} &&
        (atlas->TexPixelsAlpha8 != nullptr || atlas->TexPixelsRGBA32 != nullptr)) {
        atlas->ClearTexData();
    }
    const auto frame_begin_started = sampled ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
    if (state->imgui_frame_skipped.load(std::memory_order_acquire)) {
        ImGuiIO& io = ImGui::GetIO();
        io.ClearEventsQueue();
        io.ClearInputKeys();
        io.ClearInputMouse();
        state->imgui_frame_skipped.store(false, std::memory_order_release);
    }
    UpdateMenuCursor(*state, cabbird::HostUiMenusCaptureMouse());
    ImGui_ImplWin32_NewFrame();
    FeedPolledInput(*state);
    ImGui::NewFrame();
    cabbird::PrepareHostUiFrame();
    if (sampled) {
        state->performance.Record(
            EmbeddedPerformanceStage::RenderFrameBegin,
            std::chrono::steady_clock::now() - frame_begin_started);
    }
    bool input_frame_published{};
    {
        auto phase_started = sampled ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
        input_frame_published = PublishEmbeddedInputFrame(*state);
        if (sampled) {
            const auto phase_completed = std::chrono::steady_clock::now();
            state->performance.Record(
                EmbeddedPerformanceStage::RenderInput,
                phase_completed - phase_started);
            phase_started = phase_completed;
        }
        DrawPlatformUi();
        if (sampled) {
            const auto phase_completed = std::chrono::steady_clock::now();
            state->performance.Record(
                EmbeddedPerformanceStage::RenderPlatformUi,
                phase_completed - phase_started);
            phase_started = phase_completed;
        }
        if (!cabbird::HostUiPluginDrawSuppressed()) {
            state->plugins->Draw(ImGui::GetCurrentContext(), cabbird::HostUiAllHidden());
        }
        if (sampled) {
            const auto phase_completed = std::chrono::steady_clock::now();
            state->performance.Record(
                EmbeddedPerformanceStage::RenderPluginDraw,
                phase_completed - phase_started);
            phase_started = phase_completed;
        }
        if (input_frame_published) PublishEmbeddedUiCapture(*state);
        if (sampled) {
            state->performance.Record(
                EmbeddedPerformanceStage::RenderCapture,
                std::chrono::steady_clock::now() - phase_started);
        }
    }
    plugin_frame_lock.unlock();
    const auto finalize_started = sampled ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
    if (probing) {
        const ImVec2 origin = ImGui::GetMainViewport()->Pos;
        auto* marker = ImGui::GetForegroundDrawList();
        marker->AddRectFilled(
            ImVec2(origin.x + 2.0F, origin.y + 2.0F),
            ImVec2(origin.x + 30.0F, origin.y + 30.0F),
            IM_COL32(255, 0, 255, 255));
        marker->AddRectFilled(
            ImVec2(origin.x + 16.0F, origin.y + 2.0F),
            ImVec2(origin.x + 30.0F, origin.y + 30.0F),
            IM_COL32(0, 255, 255, 255));
    }
    // The overlay pass.  It runs with the ImGui frame still OPEN and before Render(), so
    // subscriptions draw into the background draw list -- underneath every host window,
    // which is what an ESP needs.  Placed after the plugin windows on purpose: a plugin's
    // draw callback is where it decides WHAT to draw, and this is where it is told the
    // frame is real (viewport size, projection) and gets to put pixels down.
    //
    // Costs nothing when nobody subscribed -- RunHostOverlayFrame returns before touching
    // ImGui in that case, so an ordinary session pays one taken mutex and an empty copy.
    if (!cabbird::HostUiAllHidden()) {
        cabbird::RunHostOverlayFrame(ImGui::GetCurrentContext(), &CabbirdUiFontForPixelSize);
    }
    ImGui::Render();
    if (ImGui::GetIO().WantSaveIniSettings) CaptureImGuiSettings(*state);
    cabbird::glass::PrepareDrawData(ImGui::GetDrawData());
    NotifyRenderThread(*state, capture_generation);
    if (sampled) {
        state->performance.Record(
            EmbeddedPerformanceStage::RenderFinalize,
            std::chrono::steady_clock::now() - finalize_started);
    }
    ui_timer.Stop();
    }

    PerformanceTimer command_timer(
        state->performance, EmbeddedPerformanceStage::RenderCommands, sampled);
    if (state->d3d11_context == nullptr) {
        static_cast<void>(ReleaseGraphics(*state, RendererLifecycle::DeviceLost));
        return;
    }
    ImDrawData* const draw_data = skip_imgui_frame ? nullptr : ImGui::GetDrawData();
    // Even an empty UI frame needs a usable target before it can keep this
    // chain selected; a failed GetBuffer must not renew its ownership timeout.
    if (!CreateD3D11RenderTarget(*state) || state->d3d11_render_target.Get() == nullptr) {
        ReleaseD3D11RenderTarget(*state);
        state->completed_ui_frame = false;
        ReportEmbeddedGate(*state, "could not acquire the current D3D11 back buffer");
        return;
    }
    if (draw_data != nullptr && HasOverlayDrawCommands(draw_data)) {
        cabbird::glass::RenderDrawData(state->d3d11_context, draw_data,
            state->d3d11_render_target.Get());
    }
    ReleaseD3D11RenderTarget(*state);
    state->completed_ui_frame = !skip_imgui_frame;
    state->last_source_present = std::chrono::steady_clock::now();
    command_timer.Stop();
    // Lifecycle mutations are submitted only after the render mutex and the
    // plugin draw lock have been released, so a slow reload cannot block
    // Resize/Present teardown.
    }
    retired_source.Reset();
    FlushPlatformUiActions();
}
void PrepareEmbeddedResize(IDXGISwapChain* swap_chain) {
    auto* const state = g_state.load(std::memory_order_acquire);
    if (state == nullptr) return;
    std::scoped_lock lock(state->render_mutex);
    if (state->source_swap_chain != swap_chain ||
        state->renderer.load() != RendererLifecycle::Ready) return;
    state->completed_ui_frame = false;
    state->renderer = RendererLifecycle::ResizePending;
    // DXGI rejects ResizeBuffers while a view still references its backbuffer.
    ReleaseD3D11RenderTarget(*state);
}

void CompleteEmbeddedResize(IDXGISwapChain* swap_chain) {
    auto* const state = g_state.load(std::memory_order_acquire);
    if (state == nullptr) return;
    std::scoped_lock lock(state->render_mutex);
    if (state->source_swap_chain != swap_chain ||
        state->renderer.load() != RendererLifecycle::ResizePending) return;
    // Recover the current buffer even when ResizeBuffers failed: DXGI retains
    // the old buffers on failure, and the overlay must keep drawing on them.
    if (CreateD3D11RenderTarget(*state)) {
        ReleaseD3D11RenderTarget(*state);
        state->last_source_present = std::chrono::steady_clock::now();
        state->renderer = RendererLifecycle::Ready;
    } else {
        static_cast<void>(ReleaseGraphics(*state, RendererLifecycle::DeviceLost));
    }
}

void HandlePresentResult(IDXGISwapChain* swap_chain, HRESULT result) {
    if (result != DXGI_ERROR_DEVICE_REMOVED && result != DXGI_ERROR_DEVICE_RESET) return;
    auto* state = g_state.load(std::memory_order_acquire);
    if (state == nullptr) return;
    std::scoped_lock lock(state->render_mutex);
    if (state->source_swap_chain == swap_chain) {
        static_cast<void>(ReleaseGraphics(*state, RendererLifecycle::DeviceLost));
    }
}

}  // namespace cabbird::embedded
