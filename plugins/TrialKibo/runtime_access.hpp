#pragma once

#include "cabbird/sdk/il2cpp.hpp"

#include <array>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace trial_kibo {
struct DictionaryLayout {
    std::uint32_t wide_size{}, narrow_size{}, hash{}, next{}, key{}, wide_value{}, narrow_value{};
};
enum class StorageKind { Reference, Integer, Floating, Boolean, Unknown };
struct Storage {
    StorageKind kind{StorageKind::Unknown};
    std::size_t size{};
    CabbirdIl2CppClassV1* klass{};
};

class Runtime final : public cabbird::sdk::il2cpp::Context {
public:
    Runtime(const CabbirdIl2CppApiV2& api, const DictionaryLayout& layout)
        : cabbird::sdk::il2cpp::Context(api.v1), api_(api), layout_(layout) {}
    const CabbirdIl2CppApiV2& Extended() const noexcept { return api_; }

    Storage Describe(const CabbirdIl2CppTypeV1* type) const {
        if (!type || api_.il2cpp_type_is_byref(type)) return {};
        auto* klass = api_.il2cpp_class_from_type(type);
        if (!klass) return {};
        if (!api_.il2cpp_class_is_valuetype(klass)) return {StorageKind::Reference, sizeof(void*), klass};
        std::uint32_t alignment{};
        const auto size = api_.il2cpp_class_value_size(klass, &alignment);
        if (size <= 0) return {};
        const auto name = TypeName(type);
        if (name == "System.Boolean" && size == sizeof(bool)) return {StorageKind::Boolean, sizeof(bool), klass};
        if ((name == "System.Single" && size == sizeof(float)) ||
            (name == "System.Double" && size == sizeof(double)))
            return {StorageKind::Floating, static_cast<std::size_t>(size), klass};
        if (name == "System.Int32" || name == "System.UInt32" || name == "System.Int64" ||
            name == "System.UInt64" || name == "System.Int16" || name == "System.UInt16" ||
            name == "System.Byte" || name == "System.SByte" || api_.il2cpp_class_is_enum(klass))
            return {StorageKind::Integer, static_cast<std::size_t>(size), klass};
        return {StorageKind::Unknown, static_cast<std::size_t>(size), klass};
    }

    Storage Field(CabbirdIl2CppObjectV1* object, CabbirdFieldInfoV1* field, bool is_static = false) const {
        if (!field || ((Functions().il2cpp_field_get_flags(field) & 0x10u) != 0) != is_static) return {};
        const auto storage = Describe(Functions().il2cpp_field_get_type(field));
        if (!storage.size) return {};
        if (!is_static) {
            if (!object) return {};
            const auto offset = api_.il2cpp_field_get_offset(field);
            const auto size = api_.il2cpp_class_instance_size(Functions().il2cpp_object_get_class(object));
            if (size <= 0 || offset > static_cast<std::size_t>(size) ||
                storage.size > static_cast<std::size_t>(size) - offset) return {};
        }
        return storage;
    }

    template<class T> static constexpr StorageKind NativeKind() {
        if constexpr (std::is_same_v<T, bool>) return StorageKind::Boolean;
        else if constexpr (std::is_integral_v<T>) return StorageKind::Integer;
        else if constexpr (std::is_floating_point_v<T>) return StorageKind::Floating;
        else return StorageKind::Unknown;
    }
    template<class T> bool ReadScalar(CabbirdIl2CppObjectV1* object, const char* name, T& value) {
        if constexpr (NativeKind<T>() == StorageKind::Unknown) return false;
        if (!object || !name) return false;
        auto* field = FindField(Functions().il2cpp_object_get_class(object), name);
        const auto storage = Field(object, field);
        if (storage.kind != NativeKind<T>() || storage.size != sizeof(T)) return false;
        Functions().il2cpp_field_get_value(object, field, &value);
        return true;
    }
    template<class T> bool WriteScalar(CabbirdIl2CppObjectV1* object, const char* name, const T* value) {
        if constexpr (NativeKind<T>() == StorageKind::Unknown) return false;
        if (!object || !name || !value) return false;
        auto* field = FindField(Functions().il2cpp_object_get_class(object), name);
        const auto storage = Field(object, field);
        if (storage.kind != NativeKind<T>() || storage.size != sizeof(T)) return false;
        return SetField(object, field, const_cast<T*>(value));
    }
    bool ReadReference(CabbirdIl2CppObjectV1* object, const char* name, CabbirdIl2CppObjectV1*& value) {
        value = nullptr;
        if (!object || !name) return false;
        auto* field = FindField(Functions().il2cpp_object_get_class(object), name);
        if (Field(object, field).kind != StorageKind::Reference) return false;
        Functions().il2cpp_field_get_value(object, field, &value);
        if (value) RegisterArray(value);
        return true;
    }
    bool WriteReference(CabbirdIl2CppObjectV1* object, const char* name, CabbirdIl2CppObjectV1* value) {
        if (!object || !name) return false;
        auto* field = FindField(Functions().il2cpp_object_get_class(object), name);
        const auto storage = Field(object, field);
        if (storage.kind != StorageKind::Reference ||
            (value && !Functions().il2cpp_class_is_assignable_from(storage.klass, Functions().il2cpp_object_get_class(value))))
            return false;
        // IL2CPP takes the reference itself here, including a legal null value.
        return SetField(object, field, value);
    }

    // Retain no managed object or API table beyond this synchronous Game callback.
    void RegisterArray(CabbirdIl2CppObjectV1* array) {
        if (!array || arrays_.contains(array)) return;
        auto* klass = Functions().il2cpp_object_get_class(array);
        if (!TypeName(Functions().il2cpp_class_get_type(klass)).ends_with(']')) return;
        auto* element = api_.il2cpp_class_get_element_class(klass);
        if (!element) return;
        Array info;
        info.start = reinterpret_cast<std::uintptr_t>(array) + ArrayElementBase();
        info.length = Functions().il2cpp_array_length(array);
        info.element = Describe(Functions().il2cpp_class_get_type(element));
        info.stride = info.element.size;
        if (info.element.kind == StorageKind::Unknown) {
            const auto size = info.element.size;
            const auto header = ObjectHeader();
            const auto value_offset = size == layout_.wide_size ? layout_.wide_value : layout_.narrow_value;
            if (size != layout_.wide_size && size != layout_.narrow_size)
                throw std::runtime_error("Dictionary Entry size does not match the active profile");
            const std::array<std::pair<const char*, std::uint32_t>, 4> fields{{
                {"hashCode", layout_.hash}, {"next", layout_.next}, {"key", layout_.key}, {"value", value_offset}}};
            for (const auto& [name, expected] : fields) {
                auto* field = FindField(element, name);
                if (!field || (Functions().il2cpp_field_get_flags(field) & 0x10u) != 0 ||
                    api_.il2cpp_field_get_offset(field) != header + expected)
                    throw std::runtime_error("Dictionary Entry field offset does not match the active profile");
                const auto storage = Describe(Functions().il2cpp_field_get_type(field));
                if (storage.kind == StorageKind::Unknown || !storage.size || expected > size || storage.size > size - expected)
                    throw std::runtime_error("Dictionary Entry field type or storage size is unsupported");
                if ((std::strcmp(name, "hashCode") == 0 || std::strcmp(name, "next") == 0) &&
                    (TypeName(Functions().il2cpp_field_get_type(field)) != "System.Int32" ||
                     storage.kind != StorageKind::Integer || storage.size != sizeof(std::int32_t)))
                    throw std::runtime_error("Dictionary Entry hash/next must use the profile's signed 32-bit markers");
                info.fields.push_back({expected, storage});
            }
            info.entry = true;
        }
        if (!info.stride || !ArrayElementBase()) throw std::runtime_error("Array element layout is unavailable");
        arrays_.emplace(array, std::move(info));
    }
    std::size_t EntryStride(CabbirdIl2CppObjectV1* array, std::size_t expected) {
        RegisterArray(array);
        const auto found = arrays_.find(array);
        if (found == arrays_.end() || !found->second.entry || found->second.stride != expected)
            throw std::runtime_error("Dictionary Entry kind does not match this operation");
        return found->second.stride;
    }
    bool AllowsRead(std::uintptr_t address, std::size_t size, StorageKind kind) const {
        for (const auto& [array, info] : arrays_) {
            if (address < info.start || !info.stride) continue;
            const auto delta = address - info.start;
            if (delta / info.stride >= info.length) continue;
            const auto offset = delta % info.stride;
            if (!info.entry) return offset == 0 && info.element.kind == kind && info.element.size == size;
            for (const auto& [member_offset, storage] : info.fields)
                if (offset == member_offset) return storage.kind == kind && storage.size == size;
            return false;
        }
        return false;
    }

private:
    static bool SetFieldImpl(const CabbirdIl2CppApiV2* api, CabbirdIl2CppObjectV1* object,
                             CabbirdFieldInfoV1* field, void* value) {
        __try { api->il2cpp_field_set_value(object, field, value); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool SetField(CabbirdIl2CppObjectV1* object, CabbirdFieldInfoV1* field, void* value) const {
        return SetFieldImpl(&api_, object, field, value);
    }
    std::size_t ObjectHeader() {
        auto* object = FindClassAnyImage("System", "Object");
        const auto size = object ? api_.il2cpp_class_instance_size(object) : 0;
        if (size <= 0) throw std::runtime_error("Managed object header size is unavailable");
        return static_cast<std::size_t>(size);
    }
    struct Array {
        std::uintptr_t start{};
        std::uint32_t length{};
        std::size_t stride{};
        Storage element;
        bool entry{};
        std::vector<std::pair<std::size_t, Storage>> fields;
    };
    const CabbirdIl2CppApiV2& api_;
    const DictionaryLayout& layout_;
    std::unordered_map<CabbirdIl2CppObjectV1*, Array> arrays_;
};
} // namespace trial_kibo
