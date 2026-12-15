#pragma once
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/ipc.h"
#include <atomic>
#include <cstring>

namespace cabbird::plugins {
// Optional cooperation between automation plugins, over the existing IPC ABI
// Request: empty; response: a little-endian UInt32, 0 idle / 1 traversing
inline constexpr auto kExplorationBusyEndpoint = "cabbird.exploration-tools.busy";
inline constexpr CabbirdIpcSchemaHashV1 kExplorationBusyRequest{{
    0xa9,0x22,0x75,0xac,0xe4,0x8a,0xb0,0x94,0x5a,0xbb,0x0c,0xef,0xaa,0x9a,0xfb,0xb0,
    0x68,0xea,0xe1,0xe2,0x2f,0xc1,0x3f,0x0f,0x75,0xc5,0x9c,0x71,0x84,0x04,0xaf,0x47}};
inline constexpr CabbirdIpcSchemaHashV1 kExplorationBusyResponse{{
    0xe1,0x12,0x6c,0x05,0xa6,0x55,0x5e,0xcc,0xec,0xa5,0x63,0x1f,0xe6,0x44,0xb5,0xf2,
    0x09,0xf2,0xe1,0x8f,0x81,0xc4,0x43,0x95,0xfe,0x98,0x9e,0xd5,0x51,0xff,0x69,0x5c}};
class ExplorationStatus final {
public:
    void Bind(const CabbirdHostApiV1* host) noexcept {
        const auto service = sdk::Host(host).Query<CabbirdIpcServiceV1>(CABBIRD_IPC_SERVICE_V1_ID);
        ipc_ = service && service->struct_size >= sizeof(*service.get()) && service->invoke ? service.get() : nullptr;
    }
    // Optional provider absence is idle; querying this never enables a plugin
    bool Busy() const noexcept {
        if (!ipc_) return false;
        CabbirdIpcEndpointSelectorV1 selector{sizeof(selector)};
        selector.endpoint_id = sdk::StringView(kExplorationBusyEndpoint); selector.major_version = 1;
        selector.request_schema = kExplorationBusyRequest; selector.response_schema = kExplorationBusyResponse;
        std::uint8_t response[4]{}; std::size_t size = sizeof(response);
        const auto status = ipc_->invoke(ipc_->user, &selector, {}, {response, sizeof(response)}, &size);
        return sdk::Succeeded(status) && size == sizeof(response) && response[0] == 1 && !response[1] && !response[2] && !response[3];
    }
private:
    const CabbirdIpcServiceV1* ipc_{};
};
class ExplorationStatusProvider final {
public:
    CabbirdStatusV1 Bind(const CabbirdHostApiV1* host) noexcept {
        const auto service = sdk::Host(host).Query<CabbirdIpcServiceV1>(CABBIRD_IPC_SERVICE_V1_ID);
        ipc_ = service && service->struct_size >= sizeof(*service.get()) && service->register_endpoint && service->unregister_endpoint ? service.get() : nullptr;
        if (!ipc_) return {CABBIRD_STATUS_V1_UNAVAILABLE, 0, {}};
        CabbirdIpcEndpointDescriptorV1 descriptor{sizeof(descriptor)};
        descriptor.endpoint_id = sdk::StringView(kExplorationBusyEndpoint); descriptor.major_version = 1;
        descriptor.request_schema = kExplorationBusyRequest; descriptor.response_schema = kExplorationBusyResponse;
        descriptor.modes = CABBIRD_IPC_MODE_V1_SYNC_REQUEST; descriptor.affinity = CABBIRD_IPC_AFFINITY_V1_CALLER;
        descriptor.timeout_milliseconds = 5; descriptor.maximum_response_bytes = 4; descriptor.maximum_queue_depth = 1;
        return ipc_->register_endpoint(ipc_->user, &descriptor, Read, this, &endpoint_);
    }
    void Set(bool busy) noexcept { busy_.store(busy, std::memory_order_release); }
    bool Stop() noexcept {
        Set(false);
        if (!endpoint_.id) return true;
        const auto status = ipc_->unregister_endpoint(ipc_->user, endpoint_);
        if (!sdk::Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return false;
        endpoint_ = {}; return true;
    }
private:
    static CabbirdStatusV1 CABBIRD_CALL Read(void* raw, const CabbirdIpcRequestContextV1*, CabbirdByteSpanV1 request,
                                           CabbirdMutableByteSpanV1 response, std::size_t* size) noexcept {
        if (request.size || !size) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
        const auto capacity = *size; *size = 4;
        if (!response.data || response.size < 4 || capacity < 4) return {CABBIRD_STATUS_V1_BUFFER_TOO_SMALL, 0, {}};
        const auto& owner = *static_cast<ExplorationStatusProvider*>(raw);
        const std::uint8_t value[4]{static_cast<std::uint8_t>(owner.busy_.load(std::memory_order_acquire) ? 1 : 0), 0, 0, 0};
        std::memcpy(response.data, value, sizeof(value)); return sdk::Ok();
    }
    const CabbirdIpcServiceV1* ipc_{};
    CabbirdGenerationHandleV1 endpoint_{};
    std::atomic_bool busy_{};
};
} // namespace cabbird::plugins
