#pragma once

#include "cabbird/unitymem_compat.hpp"
#include <memory>

struct ID3D11Device;
struct ImGuiContext;

namespace cabbird {

class UiResourceRenderBackend;

// Plugin textures for the standalone platform window. The embedded overlay
// publishes its own backend; a client that keeps the overlay in a separate
// window (the Japanese client does) had none, so plugin pictures stayed queued
// and never drew. Textures only: plugin fonts keep their existing behaviour.
// The backend draws with the window's own device and ImGui context and must be
// withdrawn from PluginManager before either is destroyed.
[[nodiscard]] std::shared_ptr<UiResourceRenderBackend>
CreateStandaloneUiResourceRenderBackend(ID3D11Device* device, ImGuiContext* context) noexcept;

}  // namespace cabbird
