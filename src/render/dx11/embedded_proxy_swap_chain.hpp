#pragma once

#include <Windows.h>

namespace cabbird::embedded {

struct OptiScalerBridge final {
    void* const* vtable{};
    // Holds one reference, which the caller frees after it stops using the table.
    HMODULE module{};
};

// The vtable of the swap chain OptiScaler hands a D3D11 game while its
// DX11-to-DX12 frame generation bridge is active, or nothing when OptiScaler is
// not loaded.
//
// In that mode the native DXGI Present only ever sees a D3D12 chain and a
// hidden window, so the game-facing proxy is the one place where a D3D11
// overlay can still draw. The table is looked up, never created: building a
// second chain through OptiScaler replaces the game's own frame generation
// chain.
[[nodiscard]] OptiScalerBridge FindOptiScalerBridge() noexcept;

}  // namespace cabbird::embedded
