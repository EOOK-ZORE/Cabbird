#include "home_scan.hpp"

#include "home_data.hpp"

#include "cabbird/sdk/il2cpp.hpp"

#include <string>

namespace home_kibo {
using namespace cabbird::sdk;

namespace {
// Mirrors the shape lookup used by UnityDump/catalog.hpp: LuaManager.IsLuaStarted
// is a static bool, DoString(string) is a static Object[] and the first element
// carries the script result.
bool RunLua(const CabbirdIl2CppApiV1& api, const char* source, std::string& output,
            std::string& error) {
    try {
        if (!api.il2cpp_method_get_return_type || !api.il2cpp_method_get_flags ||
            !api.il2cpp_object_unbox || !api.il2cpp_string_new ||
            !api.il2cpp_object_get_class || !api.il2cpp_class_get_type) {
            error = "lua-api";
            return false;
        }
        il2cpp::Context runtime(api);
        // One game thread per plugin generation. Cache metadata only; managed
        // objects and the borrowed API table remain local to this call.
        static const CabbirdMethodInfoV1* started{};
        static const CabbirdMethodInfoV1* method{};
        if (!started || !method) {
            auto* klass = runtime.FindClassAnyImage("Lens.Framework.Managers", "LuaManager");
            if (!klass) {
                error = "lua-class";
                return false;
            }
            started = runtime.FindMethodBySignature(klass, "IsLuaStarted", {});
            method = runtime.FindMethodBySignature(klass, "DoString", {"System.String"});
            if (!started || runtime.TypeName(api.il2cpp_method_get_return_type(started)) != "System.Boolean" ||
                !(api.il2cpp_method_get_flags(started, nullptr) & 0x10) ||
                !method || runtime.TypeName(api.il2cpp_method_get_return_type(method)) != "System.Object[]" ||
                !(api.il2cpp_method_get_flags(method, nullptr) & 0x10)) {
                started = method = nullptr;
                error = "lua-method";
                return false;
            }
        }
        const auto readString = [&](CabbirdIl2CppObjectV1* object) -> std::optional<std::string> {
            auto* type = api.il2cpp_object_get_class(object);
            if (!type || runtime.TypeName(api.il2cpp_class_get_type(type)) != "System.String")
                return {};
            return runtime.ReadString(object, 4 * 1024 * 1024);
        };
        CabbirdIl2CppObjectV1* flag{};
        if (!runtime.Invoke(started, nullptr, nullptr, &flag) || !flag) {
            error = "lua-started";
            return false;
        }
        const auto* value = static_cast<const bool*>(api.il2cpp_object_unbox(flag));
        if (!value || !*value) {
            error = "lua-off";
            return false;
        }
        auto* text = api.il2cpp_string_new(source);
        if (!text) {
            error = "lua-source";
            return false;
        }
        void* arguments[]{text};
        CabbirdIl2CppObjectV1* result{};
        CabbirdIl2CppObjectV1* exception{};
        if (!runtime.Invoke(method, nullptr, arguments, &result, &exception) || !result) {
            error = "lua-invoke";
            if (exception) {
                try {
                    auto* exception_class = api.il2cpp_object_get_class(exception);
                    const auto* getter = runtime.FindMethod(exception_class, "get_Message", 0);
                    CabbirdIl2CppObjectV1* message{};
                    if (getter && runtime.Invoke(getter, exception, nullptr, &message) && message) {
                        const auto detail = readString(message);
                        if (detail && !detail->empty()) error = "lua: " + *detail;
                    }
                } catch (...) {
                }
            }
            return false;
        }
        CabbirdIl2CppObjectV1* item{};
        if (!runtime.ArrayReferenceAt(result, 0, &item) || !item) {
            error = "lua-result";
            return false;
        }
        const auto text_result = readString(item);
        if (!text_result) {
            error = "lua-string";
            return false;
        }
        output = *text_result;
        return true;
    } catch (...) {
        error = "lua-native";
        return false;
    }
}
}  // namespace

bool RunScript(const CabbirdIl2CppApiV1& api, const char* source, std::string& output,
               std::string& error) {
    return RunLua(api, source, output, error);
}

bool Scan(const CabbirdIl2CppApiV1& api, std::string& output, std::string& error) {
    // Run the helpers and both scan blocks in one Lua chunk.
    std::string source(kBuildingOccupancyLua);
    source += kHomeReadLua;
    source += kScanLuaA;
    source += kScanLuaB;
    return RunLua(api, source.c_str(), output, error);
}

}  // namespace home_kibo
