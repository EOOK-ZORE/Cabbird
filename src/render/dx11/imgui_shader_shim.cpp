// Dear ImGui's DX11 backend compiles its two shaders with D3DCompile when it creates the
// device objects, which makes the core image import D3DCOMPILER_47.dll.  Some clients refuse
// that module before the loader ever runs its initialiser -- the Japan client's anti-cheat
// answers LoadLibraryW for it with a fake handle -- so a manually mapped image can never
// resolve that import there.
//
// The backend is therefore compiled with `D3DCompile` renamed to this function, and CMake
// compiles the same shaders ahead of time (cmake/CabbirdShaders.cmake) into the byte arrays
// included below.  Nothing in the image references d3dcompiler_47 -- not even D3DCreateBlob,
// which only that module exports -- so rendering performs no HLSL compilation at runtime.  This
// is the "compile once, keep the blobs" solution the upstream backend recommends, and it keeps
// the image independent of a DLL that anti-cheat clients are entitled to refuse.

#include <Windows.h>

#include <d3d11.h>

#include <atomic>
#include <cstring>
#include <new>

#include "cabbird/shaders/kImguiDx11Ps.h"
#include "cabbird/shaders/kImguiDx11Vs.h"

namespace {

// Minimal ID3DBlob over the ahead-of-time bytecode, which lives for the process lifetime.
// It holds the pointer instead of copying the bytes: the compile entry point is noexcept, and
// a failing std::vector allocation there would terminate the process.
class ShaderBlob final : public ID3DBlob {
public:
    ShaderBlob(const BYTE* data, const SIZE_T size) noexcept : data_(data), size_(size) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id, void** object) override {
        if (object == nullptr) return E_POINTER;
        if (interface_id == __uuidof(IUnknown) || interface_id == __uuidof(ID3DBlob)) {
            *object = static_cast<ID3DBlob*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references_;
        if (remaining == 0) delete this;
        return remaining;
    }
    LPVOID STDMETHODCALLTYPE GetBufferPointer() override {
        return const_cast<BYTE*>(data_);
    }
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return size_; }

private:
    ~ShaderBlob() = default;
    const BYTE* data_;
    SIZE_T size_;
    std::atomic<ULONG> references_{1};
};

}  // namespace

extern "C" HRESULT WINAPI CabbirdImguiD3DCompile(
    LPCVOID /*source*/, SIZE_T /*source_size*/, LPCSTR /*source_name*/,
    const D3D_SHADER_MACRO* /*defines*/, ID3DInclude* /*include*/,
    LPCSTR /*entry_point*/, LPCSTR target, UINT /*flags1*/, UINT /*flags2*/,
    ID3DBlob** code, ID3DBlob** errors) noexcept {
    if (errors != nullptr) *errors = nullptr;
    if (code == nullptr || target == nullptr) return E_INVALIDARG;
    *code = nullptr;

    const BYTE* bytecode{};
    SIZE_T size{};
    if (std::strcmp(target, "vs_4_0") == 0) {
        bytecode = kImguiDx11Vs;
        size = sizeof(kImguiDx11Vs);
    } else if (std::strcmp(target, "ps_4_0") == 0) {
        bytecode = kImguiDx11Ps;
        size = sizeof(kImguiDx11Ps);
    } else {
        return E_INVALIDARG;
    }

    auto* blob = new (std::nothrow) ShaderBlob(bytecode, size);
    if (blob == nullptr) return E_OUTOFMEMORY;
    *code = blob;
    return S_OK;
}
