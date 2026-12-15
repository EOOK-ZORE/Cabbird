#include "world_wardrobe.hpp"
#include "world.hpp"
#include "runtime.hpp"
#include <nlohmann/json.hpp>
#include <array>
#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <source_location>
#include <stdexcept>
#include <utility>
#include <vector>

namespace cabbird::plugins::appearance::world_wardrobe {
namespace {
// Legacy reference: 0x180045B70 consumes clothes/preset packets locally; 0x1800507E0
// unlocks table IDs via SCClothesInfo; 0x18003FCC0 saves ClothesInfo fields.
// CN/global metadata supplies every class, field, method, and managed size.
// No original object offsets or container layouts are used here.
Il2cpp* api{};
using Root = std::unique_ptr<ManagedRoot>;
using Json = nlohmann::json;
bool ready{}, enabled{}, restore_pending{};
bool clothing_catalog_known{};
unsigned clothing_catalog_count{};
std::string bind_error, operation_error, selection;
Json legacy_player={{"meta",nullptr},{"parts",Json::array()}};
bool legacy_player_known{},legacy_apply_pending{},legacy_export_pending{};
ULONGLONG next_tick{};
struct Bindings {
    void *clothes{}, *sync{}, *i32{}, *u32{}, *stream{};
    void *avatar_field{}, *unlock_field{}, *sex_field{};
    const void *manager{}, *player{}, *adapter{}, *populate{}, *refresh{}, *sync_clothes{};
    const void *table{}, *table_count{}, *table_keys{}, *msg_id{}, *clone{}, *serialize{}, *deserialize{};
    const void *stream_ctor{}, *stream_bytes_ctor{}, *to_array{}, *base64{}, *unbase64{};
    const void *sync_ctor{}, *set_unlocks{}, *get_unlocks{}, *array_set{};
    std::uint16_t clothes_msg{}, preset_msg{};
    struct Field { void* field; std::string name; std::string type; };
    std::vector<Field> fields;
} b;
struct SavedField {
    void* field{};
    std::int32_t scalar{}, applied_scalar{};
    bool integer{}, owned{};
    Root reference, applied_reference;
};
struct Snapshot {
    Root player, avatar, unlocks;
    std::vector<SavedField> fields;
    std::vector<std::int32_t> unlocked, added;
    bool mutated{}, fields_written{}, applied_valid{}, ownership_failed{};
};
std::unique_ptr<Snapshot> snapshot;
MethodHook sync_hook, populate_hook;
using PopulateFunction = void(*)(ManagedObject*, ManagedObject*, const void*);
PopulateFunction original_sync{}, original_populate{};
bool own_mutation{}, reapply_pending{};
struct OwnMutation {
    bool previous{own_mutation};
    OwnMutation() { own_mutation=true; }
    ~OwnMutation() { own_mutation=previous; }
};
void InstallTrackingHooks();

[[noreturn]] void Fail(std::string message) { throw std::runtime_error(std::move(message)); }
Root Hold(ManagedObject* object, std::string_view context = {},
          std::source_location location = std::source_location::current()) {
    if (!object) {
        const auto source = context.empty() ? std::string_view(location.function_name()) : context;
        Fail("Wardrobe managed result is null [" + std::string(source) +
             " | world_wardrobe.cpp:" + std::to_string(location.line()) + "]");
    }
    auto root = std::make_unique<ManagedRoot>(*api, object);
    if (!root->Get()) Fail("Cannot retain wardrobe managed object");
    return root;
}
void* Class(std::string_view ns, std::string_view name) {
    auto* klass = api->FindClass(ns, name);
    if (!klass) Fail("Missing wardrobe class: " + std::string(ns) + "." + std::string(name));
    return klass;
}
const void* Method(void* klass, std::string_view name,
                   std::initializer_list<std::string_view> args, std::string_view result,
                   bool is_static = false) {
    auto* method = api->FindMethod(klass, name, {args.begin(), args.size()}, result, is_static);
    if (!method) Fail("Missing wardrobe method signature: " + std::string(name));
    return method;
}
void* Field(void* klass, std::string_view name, std::string_view type) {
    auto* field = api->FindField(klass, name, type, false);
    if (!field) Fail("Missing wardrobe field/type: " + std::string(name));
    return field;
}
ManagedObject* Call(const void* method, ManagedObject* object = nullptr,
                    std::initializer_list<void*> args = {}) {
    std::string error;
    void* instance = object;
    if (object && api->class_is_valuetype(api->object_get_class(object))) instance = api->object_unbox(object);
    auto* result = api->Invoke(method, instance, const_cast<void**>(args.begin()), error);
    if (!error.empty()) Fail(error);
    return result;
}
ManagedObject* Call(ManagedObject* object, std::string_view name,
                    std::initializer_list<std::string_view> signature, std::string_view result,
                    std::initializer_list<void*> args = {}) {
    return Call(Method(api->object_get_class(object), name, signature, result), object, args);
}
template<class T> T Value(ManagedObject* value) {
    if (!value) Fail("Missing wardrobe scalar result");
    std::uint32_t align{};
    if (api->class_value_size(api->object_get_class(value), &align) != sizeof(T))
        Fail("Wardrobe scalar size mismatch");
    T result{};
    std::memcpy(&result, api->object_unbox(value), sizeof(result));
    return result;
}
ManagedObject* ReadRef(ManagedObject* owner, void* field) {
    ManagedObject* result{};
    api->field_get_value(owner, field, &result);
    return result;
}
Root New(void* klass) {
    auto result = Hold(api->object_new(klass));
    Call(Method(klass, ".ctor", {}, "System.Void"), result->Get());
    return result;
}
Root DeepClone(ManagedObject* value) {
    auto result = Hold(Call(b.clone, nullptr, {value}), "ProtoBuf.Serializer.NonGeneric.DeepClone");
    if (result->Get() == value || api->object_get_class(result->Get()) != api->object_get_class(value))
        Fail("Wardrobe protobuf clone did not preserve an independent object");
    return result;
}
std::vector<std::int32_t> CopyIntegers(ManagedObject* collection, bool set = false) {
    const int count = Value<int>(Call(collection, "get_Count", {}, "System.Int32"));
    if (count < 0 || count > 65536) Fail("Wardrobe collection exceeds recovered table limit");
    auto values = Hold(api->array_new(b.i32, static_cast<std::size_t>(count)));
    int zero{};
    if (set) Call(collection, "CopyTo", {"System.Int32[]"}, "System.Void", {values->Get()});
    else Call(collection, "CopyTo", {"System.Int32[]", "System.Int32"}, "System.Void", {values->Get(), &zero});
    std::vector<std::int32_t> result;
    result.reserve(count);
    for (int i = 0; i < count; ++i) {
        std::string error;
        auto* boxed = api->ArrayElement(values->Get(), i, error);
        if (!error.empty()) Fail(error);
        result.push_back(Value<std::int32_t>(boxed));
    }
    return result;
}
std::vector<std::int32_t> Keys(ManagedObject* dictionary) {
    auto keys = Hold(Call(dictionary, "get_Keys", {}, "@ref"), "Dictionary.get_Keys");
    return CopyIntegers(keys->Get());
}
enum class DictValue { Integer, Parts, Dictionary };
Root CloneDictionary(ManagedObject* source, DictValue values) {
    auto clone = New(api->object_get_class(source));
    for (auto key : Keys(source)) {
        if (values == DictValue::Integer) {
            auto value = Value<int>(Call(source, "get_Item", {"System.Int32"}, "System.Int32", {&key}));
            Call(clone->Get(), "Add", {"System.Int32", "System.Int32"}, "System.Void", {&key, &value});
        } else {
            auto original = Hold(Call(source, "get_Item", {"System.Int32"}, "@ref", {&key}),
                                 "Dictionary.get_Item key=" + std::to_string(key));
            Root value = values == DictValue::Parts
                ? Hold(Call(original->Get(), "Clone", {}, "Azur.Gameplay.PlayerModule.PlayerModPartData"),
                       "PlayerModPartData.Clone key=" + std::to_string(key))
                : CloneDictionary(original->Get(), DictValue::Integer);
            const auto type = api->TypeName(api->class_get_type(api->object_get_class(value->Get())));
            Call(clone->Get(), "Add", {"System.Int32", type}, "System.Void", {&key, value->Get()});
        }
    }
    return clone;
}
Root CloneList(ManagedObject* source, bool parts) {
    auto clone = New(api->object_get_class(source));
    const int count = Value<int>(Call(source, "get_Count", {}, "System.Int32"));
    if (count < 0 || count > 65536) Fail("Wardrobe list exceeds recovered table limit");
    for (int i = 0; i < count; ++i) {
        if (parts) {
            auto value = Hold(Call(source, "get_Item", {"System.Int32"}, "Protocal.Cs.PartInfo", {&i}),
                              "PartInfo list item=" + std::to_string(i));
            auto cloned = DeepClone(value->Get());
            Call(clone->Get(), "Add", {"Protocal.Cs.PartInfo"}, "System.Void", {cloned->Get()});
        } else {
            auto value = Value<int>(Call(source, "get_Item", {"System.Int32"}, "System.Int32", {&i}));
            Call(clone->Get(), "Add", {"System.Int32"}, "System.Void", {&value});
        }
    }
    return clone;
}
ManagedObject* CurrentPlayer() {
    auto* current = Call(b.manager);
    if (!current) return nullptr; // Logout has no active player to refresh.
    auto manager = Hold(current);
    return Call(b.player, manager->Get());
}
void Refresh() {
    auto manager = Hold(Call(b.manager));
    auto* current = Call(b.adapter, manager->Get());
    if (!current) return; // No spawned formation exists during world teardown.
    auto adapter = Hold(current);
    bool force = true;
    const auto* actual = api->object_get_virtual_method(adapter->Get(), b.refresh);
    Call(actual ? actual : b.refresh, adapter->Get(), {nullptr, &force});
}
std::unique_ptr<Snapshot> Capture(ManagedObject* player) {
    auto saved = std::make_unique<Snapshot>();
    saved->player = Hold(player);
    saved->avatar = Hold(ReadRef(player, b.avatar_field), "MyPlayerData.avatarData");
    saved->unlocks = Hold(ReadRef(player, b.unlock_field), "MyPlayerData.unlockedClothes");
    saved->unlocked = CopyIntegers(saved->unlocks->Get(), true);
    for (const auto& field : b.fields) {
        SavedField item;
        item.field = field.field;
        if (field.type == "System.Int32") {
            item.integer = true;
            api->field_get_value(saved->avatar->Get(), field.field, &item.scalar);
        } else if (auto* value = ReadRef(saved->avatar->Get(), field.field)) {
            try {
                if (field.type == "System.String") item.reference = Hold(value); // Strings are immutable.
                else if (field.name == "m_PartInfoDict") item.reference = CloneDictionary(value, DictValue::Parts);
                else if (field.name == "m_mapSex2ClothId2PresetId") item.reference = CloneDictionary(value, DictValue::Dictionary);
                else if (field.name == "m_listDecorate") item.reference = CloneList(value, true);
                else if (field.name == "m_PartIdList") item.reference = CloneList(value, false);
                else item.reference = DeepClone(value);
            } catch (const std::exception& e) {
                Fail("Capture PlayerWardrobeData." + field.name + " | " + e.what());
            }
        }
        saved->fields.push_back(std::move(item));
    }
    return saved;
}
void RecordAppliedFields() {
    snapshot->fields_written=true;
    snapshot->applied_valid=false;
    for (auto& field : snapshot->fields) {
        field.owned=true;
        if (field.integer) api->field_get_value(snapshot->avatar->Get(),field.field,&field.applied_scalar);
        else {
            auto* value=ReadRef(snapshot->avatar->Get(),field.field);
            field.applied_reference=value?Hold(value):nullptr;
        }
    }
    snapshot->applied_valid=true;
}
void Restore(bool refresh) {
    if (!snapshot) return;
    if (snapshot->ownership_failed || (snapshot->fields_written&&!snapshot->applied_valid))
        Fail("Wardrobe applied-state ownership could not be verified");
    if (snapshot->mutated) {
        // Only values still owned by our last PopulateDecorate may be restored.
        // An external native sync replaces the baseline through the hooks below.
        if(ReadRef(snapshot->player->Get(),b.avatar_field)==snapshot->avatar->Get()) {
            for (auto& field : snapshot->fields) {
                if(!field.owned)continue;
                if (field.integer) {
                    std::int32_t current{};api->field_get_value(snapshot->avatar->Get(),field.field,&current);
                    if(current==field.applied_scalar)api->field_set_value(snapshot->avatar->Get(),field.field,&field.scalar);
                } else if(ReadRef(snapshot->avatar->Get(),field.field)==(field.applied_reference?field.applied_reference->Get():nullptr)) {
                    api->field_set_value(snapshot->avatar->Get(),field.field,field.reference?field.reference->Get():nullptr);
                }
                field.owned=false;
            }
        }
        if(ReadRef(snapshot->player->Get(),b.unlock_field)==snapshot->unlocks->Get()) {
            // Do not Clear the live set: IDs added by the game/another owner
            // after activation must survive, as must external removals.
            while(!snapshot->added.empty()) {
                auto id=snapshot->added.back();
                Call(snapshot->unlocks->Get(),"Remove",{"System.Int32"},"System.Boolean",{&id});
                snapshot->added.pop_back();
            }
        }
        if (refresh && CurrentPlayer() == snapshot->player->Get()) Refresh();
    }
    snapshot.reset();
}

Root EncodeIds(const std::vector<std::int32_t>& ids) {
    auto array = Hold(api->array_new(b.u32, ids.size()));
    for (std::size_t i = 0; i < ids.size(); ++i) {
        auto box = Hold(api->object_new(b.u32));
        const auto id = static_cast<std::uint32_t>(ids[i]);
        std::memcpy(api->object_unbox(box->Get()), &id, sizeof(id));
        auto index = static_cast<std::int32_t>(i);
        Call(b.array_set, array->Get(), {box->Get(), &index});
    }
    return array;
}
std::vector<std::int32_t> ClothingIds() {
    bool async = false;
    auto table = Hold(Call(b.table, nullptr, {&async}), "TDClothingItemTable.GetInstance");
    const int count = Value<int>(Call(b.table_count, table->Get()));
    if (count <= 0 || count > 65536) Fail("Clothing table has no loaded rows or exceeds the table limit");
    // JP's reader can keep IDs in the stream and leave m_DataOffset null.
    // The table's own enumerator supports both storage forms.
    auto iterator = Hold(Call(b.table_keys, table->Get()), "TDClothingItemTable.GetKeysEnumerator");
    auto* klass = api->object_get_class(iterator->Get());
    const auto* move = Method(klass, "MoveNext", {}, "System.Boolean");
    const auto* current = Method(klass, "get_Current", {}, "System.Int32");
    const auto* dispose = Method(klass, "Dispose", {}, "System.Void");
    std::vector<std::int32_t> ids;
    ids.reserve(count);
    int seen{};
    try {
        while (Value<bool>(Call(move, iterator->Get()))) {
            if (++seen > count) Fail("Clothing table changed during enumeration");
            const auto id = Value<std::int32_t>(Call(current, iterator->Get()));
            if (id > 0) ids.push_back(id);
        }
        if (seen != count) Fail("Clothing table enumeration is incomplete");
    } catch (...) {
        try { Call(dispose, iterator->Get()); } catch (...) {}
        throw;
    }
    Call(dispose, iterator->Get());
    if (ids.empty()) Fail("Clothing table has no IDs");
    clothing_catalog_count=static_cast<unsigned>(ids.size());clothing_catalog_known=true;
    return ids;
}
void Unlock() {
    const auto ids = ClothingIds();
    for(auto id:ids)if(std::find(snapshot->unlocked.begin(),snapshot->unlocked.end(),id)==snapshot->unlocked.end())snapshot->added.push_back(id);
    auto array = EncodeIds(ids);
    auto response = Hold(api->object_new(b.sync));
    Call(b.sync_ctor, response->Get());
    Call(b.set_unlocks, response->Get(), {array->Get()});
    snapshot->mutated = true; // Includes partial managed exceptions, so Stop still restores.
    OwnMutation own;
    Call(b.sync_clothes, snapshot->player->Get(), {response->Get()});
}
std::string Serialize(ManagedObject* clothes) {
    auto stream = Hold(api->object_new(b.stream));
    Call(b.stream_ctor, stream->Get());
    Call(b.serialize, nullptr, {stream->Get(), clothes});
    auto bytes = Hold(Call(b.to_array, stream->Get()));
    auto text = Hold(Call(b.base64, nullptr, {bytes->Get()}));
    return api->String(text->Get());
}
Root Deserialize(std::string_view saved) {
    auto text = Hold(api->string_new_len(saved.data(), static_cast<unsigned>(saved.size())));
    auto bytes = Hold(Call(b.unbase64, nullptr, {text->Get()}));
    auto stream = Hold(api->object_new(b.stream));
    Call(b.stream_bytes_ctor, stream->Get(), {bytes->Get()});
    auto type = Hold(api->type_get_object(api->class_get_type(b.clothes)));
    auto object = Hold(Call(b.deserialize, nullptr, {type->Get(), stream->Get()}));
    if (api->object_get_class(object->Get()) != b.clothes) Fail("Saved wardrobe selection is not ClothesInfo");
    return object;
}
void Apply(ManagedObject* clothes, bool refresh_model = true) {
    auto clone = DeepClone(clothes);
    // Saved clothes may belong to the other avatar sex. The original 0x18003F6D0
    // adjusts the cloned request to current avatarData.sex before PopulateDecorate.
    std::int32_t sex{};
    api->field_get_value(snapshot->avatar->Get(), b.sex_field, &sex);
    if(sex>0){auto unsigned_sex=static_cast<std::uint32_t>(sex);Call(clone->Get(),"set_sex",{"System.UInt32"},"System.Void",{&unsigned_sex});}
    snapshot->mutated = true;
    OwnMutation own;
    try { Call(b.populate, snapshot->avatar->Get(), {clone->Get()}); }
    catch (...) { try { RecordAppliedFields(); } catch (...) { snapshot->applied_valid=false; } throw; }
    RecordAppliedFields();
    if (refresh_model) Refresh();
}
void StartCurrent() {
    auto player = Hold(CurrentPlayer(), "PlayerManager.myPlayerData");
    if (snapshot && snapshot->player->Get() == player->Get() &&
        ReadRef(player->Get(),b.avatar_field)==snapshot->avatar->Get() &&
        ReadRef(player->Get(),b.unlock_field)==snapshot->unlocks->Get()) return;
    Restore(false);
    snapshot = Capture(player->Get());
    Unlock();
    if (!selection.empty()) { auto clothes = Deserialize(selection); Apply(clothes->Get()); }
}
std::uint16_t MessageId(void* klass, std::string_view name) {
    auto* field = api->FindField(klass, name, "Protocal.ProtoID.CSProtoIDType", true);
    if (!field) Fail("Missing wardrobe protocol enum: " + std::string(name));
    auto* type = api->class_from_type(api->field_get_type(field));
    std::uint32_t align{};
    if (!type || !api->class_is_enum(type) || api->class_value_size(type, &align) != 4)
        Fail("Wardrobe protocol enum size mismatch");
    std::int32_t value{};
    api->field_static_get_value(field, &value);
    if (value <= 0 || value > UINT16_MAX) Fail("Wardrobe protocol ID is out of range");
    return static_cast<std::uint16_t>(value);
}
std::uint32_t NativeU32(const Json& value){
    if(!value.is_number_integer()&&!value.is_number_unsigned())Fail("Wardrobe record integer is invalid");
    if(value.is_number_integer()&&value.get<std::int64_t>()<0)Fail("Wardrobe record integer is negative");
    const auto number=value.get<std::uint64_t>();if(number>UINT32_MAX)Fail("Wardrobe record integer exceeds UInt32");return static_cast<std::uint32_t>(number);
}
Json NativePlayer(const Json& source){
    if(!source.is_object()||!source.contains("meta")||!source.contains("parts")||!source.at("parts").is_array()||source.at("parts").size()>4096)Fail("Invalid legacy player record");
    Json result={{"meta",nullptr},{"parts",Json::array()}};
    if(!source.at("meta").is_null()){
        const auto& meta=source.at("meta");if(!meta.is_object()||!meta.at("wear").is_boolean())Fail("Invalid legacy player metadata");
        result["meta"]={{"sex",NativeU32(meta.at("sex"))},{"clothesid",NativeU32(meta.at("clothesid"))},{"wear",meta.at("wear").get<bool>()}};
    }
    for(const auto& part:source.at("parts")){
        if(!part.is_object()||!part.at("colors").is_array()||!part.at("colorFormularIds").is_array()||part.at("colors").size()>4096||part.at("colorFormularIds").size()>65536)Fail("Invalid legacy player part");
        Json item={{"type",NativeU32(part.at("type"))},{"id",NativeU32(part.at("id"))},{"stocks",NativeU32(part.at("stocks"))},{"colors",Json::array()},{"colorFormularIds",Json::array()}};
        if(item.at("id").get<std::uint32_t>()==0)Fail("Legacy player part ID must be nonzero");
        for(const auto& color:part.at("colors"))item["colors"].push_back({{"index",NativeU32(color.at("index"))},{"colorId",NativeU32(color.at("colorId"))}});
        for(const auto& formula:part.at("colorFormularIds"))item["colorFormularIds"].push_back(NativeU32(formula));
        result["parts"].push_back(std::move(item));
    }
    if(result["parts"].empty())result["meta"]=nullptr;
    else if(result["meta"].is_null())result["meta"]={{"sex",0u},{"clothesid",0u},{"wear",true}};
    return result;
}
Json CaptureLegacyPlayer(ManagedObject* clothes){
    auto parts=Hold(Call(clothes,"get_parts",{},"System.Collections.Generic.List<Protocal.Cs.PartInfo>"));
    const int count=Value<int>(Call(parts->Get(),"get_Count",{},"System.Int32"));if(count<0||count>4096)Fail("Legacy wardrobe part count is invalid");
    Json result={{"meta",{{"sex",Value<std::uint32_t>(Call(clothes,"get_sex",{},"System.UInt32"))},{"clothesid",Value<std::uint32_t>(Call(clothes,"get_clothesid",{},"System.UInt32"))},{"wear",Value<bool>(Call(clothes,"get_wear",{},"System.Boolean"))}}},{"parts",Json::array()}};
    for(int i=0;i<count;++i){
        auto part=Hold(Call(parts->Get(),"get_Item",{"System.Int32"},"Protocal.Cs.PartInfo",{&i}));
        const auto id=Value<std::uint32_t>(Call(part->Get(),"get_id",{},"System.UInt32"));if(!id)continue;
        Json item={{"type",Value<std::uint32_t>(Call(part->Get(),"get_type",{},"System.UInt32"))},{"id",id},{"stocks",Value<std::uint32_t>(Call(part->Get(),"get_stocks",{},"System.UInt32"))},{"colors",Json::array()},{"colorFormularIds",Json::array()}};
        auto colors=Hold(Call(part->Get(),"get_colors",{},"System.Collections.Generic.List<Protocal.Cs.ColorPair>"));
        const int colors_count=Value<int>(Call(colors->Get(),"get_Count",{},"System.Int32"));if(colors_count<0||colors_count>4096)Fail("Legacy wardrobe color count is invalid");
        for(int j=0;j<colors_count;++j){auto color=Hold(Call(colors->Get(),"get_Item",{"System.Int32"},"Protocal.Cs.ColorPair",{&j}));item["colors"].push_back({{"index",Value<std::uint32_t>(Call(color->Get(),"get_index",{},"System.UInt32"))},{"colorId",Value<std::uint32_t>(Call(color->Get(),"get_colorId",{},"System.UInt32"))}});}
        if(auto* formulas=Call(part->Get(),"get_colorFormularIds",{},"System.UInt32[]")){
            auto root=Hold(formulas);const auto n=api->ArrayLength(formulas);if(n>65536)Fail("Legacy wardrobe formula count is invalid");
            for(std::size_t j=0;j<n;++j){std::string why;auto* value=api->ArrayElement(formulas,j,why);if(!why.empty())Fail(why);item["colorFormularIds"].push_back(Value<std::uint32_t>(value));}
        }
        result["parts"].push_back(std::move(item));
    }
    return NativePlayer(result);
}
Root BuildLegacyPlayer(const Json& record){
    auto clothes=New(b.clothes);const auto& meta=record.at("meta");
    auto sex=NativeU32(meta.at("sex")),clothes_id=NativeU32(meta.at("clothesid"));bool wear=meta.at("wear").get<bool>();
    Call(clothes->Get(),"set_sex",{"System.UInt32"},"System.Void",{&sex});Call(clothes->Get(),"set_clothesid",{"System.UInt32"},"System.Void",{&clothes_id});Call(clothes->Get(),"set_wear",{"System.Boolean"},"System.Void",{&wear});
    auto parts=Hold(Call(clothes->Get(),"get_parts",{},"System.Collections.Generic.List<Protocal.Cs.PartInfo>"));Call(parts->Get(),"Clear",{},"System.Void");
    for(const auto& item:record.at("parts")){
        auto part=New(Class("Protocal.Cs","PartInfo"));auto type=NativeU32(item.at("type")),id=NativeU32(item.at("id")),stocks=NativeU32(item.at("stocks"));
        Call(part->Get(),"set_type",{"System.UInt32"},"System.Void",{&type});Call(part->Get(),"set_id",{"System.UInt32"},"System.Void",{&id});Call(part->Get(),"set_stocks",{"System.UInt32"},"System.Void",{&stocks});
        auto colors=Hold(Call(part->Get(),"get_colors",{},"System.Collections.Generic.List<Protocal.Cs.ColorPair>"));Call(colors->Get(),"Clear",{},"System.Void");
        for(const auto& value:item.at("colors")){auto color=New(Class("Protocal.Cs","ColorPair"));auto index=NativeU32(value.at("index")),color_id=NativeU32(value.at("colorId"));Call(color->Get(),"set_index",{"System.UInt32"},"System.Void",{&index});Call(color->Get(),"set_colorId",{"System.UInt32"},"System.Void",{&color_id});Call(colors->Get(),"Add",{"Protocal.Cs.ColorPair"},"System.Void",{color->Get()});}
        const auto& formulas=item.at("colorFormularIds");auto array=Hold(api->array_new(b.u32,formulas.size()));
        for(std::size_t i=0;i<formulas.size();++i){auto box=Hold(api->object_new(b.u32));const auto value=NativeU32(formulas[i]);std::memcpy(api->object_unbox(box->Get()),&value,sizeof(value));auto index=static_cast<int>(i);Call(b.array_set,array->Get(),{box->Get(),&index});}
        Call(part->Get(),"set_colorFormularIds",{"System.UInt32[]"},"System.Void",{array->Get()});Call(parts->Get(),"Add",{"Protocal.Cs.PartInfo"},"System.Void",{part->Get()});
    }
    return clothes;
}
void TrackingFailure(std::string_view error) noexcept {
    if(snapshot)snapshot->ownership_failed=true;
    try { operation_error=error; } catch (...) {}
}
void ObserveUnlocks(ManagedObject* player,ManagedObject* info) {
    if(!snapshot||player!=snapshot->player->Get()||!info)return;
    auto* ids=Call(b.get_unlocks,info);
    if(!ids)return;
    auto root=Hold(ids);
    const auto count=api->ArrayLength(ids);
    if(count>65536)Fail("External wardrobe unlock synchronization exceeds the table bound");
    for(std::size_t i=0;i<count;++i) {
        std::string error;auto* boxed=api->ArrayElement(ids,i,error);if(!error.empty())Fail(error);
        auto item=static_cast<std::int32_t>(Value<std::uint32_t>(boxed));
        snapshot->added.erase(std::remove(snapshot->added.begin(),snapshot->added.end(),item),snapshot->added.end());
    }
}
void ObservePopulate(ManagedObject* avatar) {
    if(!snapshot||avatar!=snapshot->avatar->Get()||ReadRef(snapshot->player->Get(),b.avatar_field)!=avatar)return;
    // PopulateDecorate is the game's complete wardrobe synchronization boundary.
    // Capture its result before scheduling our local saved selection again.
    auto updated=Capture(snapshot->player->Get());
    snapshot->fields=std::move(updated->fields);
    snapshot->fields_written=false;snapshot->applied_valid=false;
    reapply_pending=!selection.empty();
}
void SyncHook(ManagedObject* player,ManagedObject* info,const void* method) noexcept {
    auto passthrough=[&] {try {if(original_sync)original_sync(player,info,method);}catch(...){}};
    try {
        if(api&&api->RunHook(sync_hook,[&] {
            try { if(original_sync)original_sync(player,info,method); }
            catch (...) { TrackingFailure("External wardrobe synchronization failed");return; }
            if(enabled&&!own_mutation&&sync_hook.MatchesMethod(method))try{ObserveUnlocks(player,info);}catch(const std::exception& e){TrackingFailure(e.what());}catch(...){TrackingFailure("External wardrobe unlock ownership could not be captured");}
        },passthrough))return;
    }catch(...){}
    passthrough();
}
void PopulateHook(ManagedObject* avatar,ManagedObject* info,const void* method) noexcept {
    auto passthrough=[&] {try {if(original_populate)original_populate(avatar,info,method);}catch(...){}};
    try {
        if(api&&api->RunHook(populate_hook,[&] {
            try { if(original_populate)original_populate(avatar,info,method); }
            catch (...) { TrackingFailure("External wardrobe population failed");return; }
            if(enabled&&!own_mutation&&populate_hook.MatchesMethod(method))try{ObservePopulate(avatar);}catch(const std::exception& e){TrackingFailure(e.what());}catch(...){TrackingFailure("External wardrobe field ownership could not be captured");}
        },passthrough))return;
    }catch(...){}
    passthrough();
}
void InstallTrackingHooks() {
    std::string error;
    if(!sync_hook.Installed()&&!sync_hook.Install(*api,b.sync_clothes,reinterpret_cast<void*>(&SyncHook),reinterpret_cast<void**>(&original_sync),error))Fail(error);
    if(!populate_hook.Installed()&&!populate_hook.Install(*api,b.populate,reinterpret_cast<void*>(&PopulateHook),reinterpret_cast<void**>(&original_populate),error))Fail(error);
}
void ApplyPendingLegacy(){
    if(!legacy_apply_pending)return;
    if(legacy_player.at("parts").empty()){std::string why;if(!ClearSelections(why))Fail(why);return;}
    auto clothes=BuildLegacyPlayer(legacy_player);auto serialized=Serialize(clothes->Get());auto before=selection;selection=std::move(serialized);
    try{if(enabled){StartCurrent();Apply(clothes->Get());}}catch(...){selection=std::move(before);throw;}
    legacy_apply_pending=false;legacy_export_pending=false;
}
void RequireGame() { if (!api || !api->IsGameThread()) Fail("Wardrobe requires the Game dispatcher"); }
bool Deactivate(std::string& error) {
    error.clear();enabled=false;
    if(!snapshot){restore_pending=false;return true;}
    restore_pending=true;
    try { RequireGame();Restore(true);restore_pending=false;operation_error.clear();return true; }
    catch(const std::exception& e){operation_error=error=e.what();return false;}
}
}

bool Initialize(Il2cpp& bridge, std::string& error) {
    error.clear();
    if (api && api != &bridge) { error = "Stop wardrobe before replacing its IL2CPP runtime"; return false; }
    if (!bridge.IsGameThread()) { error = "Wardrobe initialization requires the Game dispatcher"; return false; }
    if (ready) return true;
    api = &bridge;
    try {
        RequireGame();
        b = {};
        auto* world = Class("Lens.Gameplay.Modules.Azur", "AzurWorld");
        auto* manager = Class("Azur.Gameplay.PlayerModule", "PlayerManager");
        auto* player = Class("Azur.Gameplay.PlayerModule", "MyPlayerData");
        auto* avatar = Class("Azur.Gameplay.PlayerModule", "PlayerWardrobeData");
        auto* adapter = Class("Azur.Gameplay.PlayerModule", "PlayerUnitAdapter");
        auto* table = Class("Azur.Gameplay.Table", "TDClothingItemTable");
        b.clothes = Class("Protocal.Cs", "ClothesInfo");
        b.sync = Class("Protocal.Cs", "SCClothesInfo");
        b.i32 = Class("System", "Int32"); b.u32 = Class("System", "UInt32");
        for (auto* type : {b.i32, b.u32}) { std::uint32_t align{}; if (api->class_value_size(type, &align) != 4) Fail("Wardrobe ID size mismatch"); }
        b.manager = Method(world, "get_playerMgr", {}, "Azur.Gameplay.PlayerModule.PlayerManager", true);
        b.player = Method(manager, "get_myPlayerData", {}, "Azur.Gameplay.PlayerModule.MyPlayerData");
        b.adapter = Method(manager, "get_myPlayerUnitAdapter", {}, "Azur.Gameplay.PlayerModule.PlayerUnitAdapter");
        b.avatar_field = Field(player, "avatarData", "Azur.Gameplay.PlayerModule.PlayerWardrobeData");
        b.unlock_field = Field(player, "unlockedClothes", "System.Collections.Generic.HashSet<System.Int32>");
        b.sex_field = Field(avatar, "sex", "System.Int32");
        b.populate = Method(avatar, "PopulateDecorate", {"Protocal.Cs.ClothesInfo"}, "System.Void");
        b.refresh = Method(adapter, "RefreshFormation", {"System.Action", "System.Boolean"}, "System.Void");
        b.sync_clothes = Method(player, "SyncClothesInfo", {"Protocal.Cs.SCClothesInfo"}, "System.Void");
        b.table = Method(table, "GetInstance", {"System.Boolean"}, "Azur.Gameplay.Table.TDClothingItemTable", true);
        b.table_count = Method(table, "get_count", {}, "System.Int32");
        b.table_keys = Method(table, "GetKeysEnumerator", {}, "@value");
        b.msg_id = Method(Class("", "NetMsgData"), "get_msgId", {}, "System.UInt16");
        auto* ids = Class("Protocal.ProtoID", "CSProtoIDType");
        b.clothes_msg = MessageId(ids, "CSProtoPlayerClothesInfoChange");
        b.preset_msg = MessageId(ids, "CSProtoPresetClothesInfoReq");
        // The original has IDs 5023 and 9816. Resolve names at runtime rather than
        // assuming those version-specific numeric values on another client.
        auto* serializer = api->FindClassUnique("NonGeneric");
        if (!serializer) Fail("Cannot uniquely resolve ProtoBuf.Serializer.NonGeneric");
        const auto serializer_type = api->TypeName(api->class_get_type(serializer));
        if (serializer_type.find("ProtoBuf.Serializer") == std::string::npos)
            Fail("NonGeneric does not belong to ProtoBuf.Serializer");
        b.clone = Method(serializer, "DeepClone", {"System.Object"}, "System.Object", true);
        b.serialize = Method(serializer, "Serialize", {"System.IO.Stream", "System.Object"}, "System.Void", true);
        b.deserialize = Method(serializer, "Deserialize", {"System.Type", "System.IO.Stream"}, "System.Object", true);
        b.stream = Class("System.IO", "MemoryStream");
        b.stream_ctor = Method(b.stream, ".ctor", {}, "System.Void");
        b.stream_bytes_ctor = Method(b.stream, ".ctor", {"System.Byte[]"}, "System.Void");
        b.to_array = Method(b.stream, "ToArray", {}, "System.Byte[]");
        auto* convert = Class("System", "Convert");
        b.base64 = Method(convert, "ToBase64String", {"System.Byte[]"}, "System.String", true);
        b.unbase64 = Method(convert, "FromBase64String", {"System.String"}, "System.Byte[]", true);
        b.sync_ctor = Method(b.sync, ".ctor", {}, "System.Void");
        b.set_unlocks = Method(b.sync, "set_unlockClothes", {"System.UInt32[]"}, "System.Void");
        b.get_unlocks = Method(b.sync, "get_unlockClothes", {}, "System.UInt32[]");
        b.array_set = Method(Class("System", "Array"), "SetValue", {"System.Object", "System.Int32"}, "System.Void");
        for (auto name : {"sex", "height", "complexion", "presetId"})
            b.fields.push_back({Field(avatar, name, "System.Int32"), name, "System.Int32"});
        for (auto name : {"headImgUrl", "halfBodyUrl", "battleHeadUrl", "halfsHeadUrl", "circleHeadUrl", "paintUrl", "bodyUrl", "presetUrl"})
            b.fields.push_back({Field(avatar, name, "System.String"), name, "System.String"});
        for (const auto& [name, type] : std::initializer_list<std::pair<const char*, const char*>>{
            {"m_PartInfoDict", "System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.PlayerModule.PlayerModPartData>"},
            {"m_listDecorate", "System.Collections.Generic.List<Protocal.Cs.PartInfo>"},
            {"m_mapSex2ClothId2PresetId", "System.Collections.Generic.Dictionary<System.Int32,System.Collections.Generic.Dictionary<System.Int32,System.Int32>>"},
            {"m_PartIdList", "System.Collections.Generic.List<System.Int32>"},
            {"m_wardrobeInfo", "Protocal.Cs.WardrobeInfo"}})
            b.fields.push_back({Field(avatar, name, type), name, type});
        bind_error.clear(); operation_error.clear(); ready = true;;
        return true;
    } catch (const std::exception& e) { b = {}; bind_error = error = e.what(); return false; }
}
bool Owns(std::string_view key) { return key == "unlockWardrobe" || key == "restoreWardrobe"; }
StatusSnapshot ReadSnapshot() {
    StatusSnapshot result;
    if(!api){result.error="Wardrobe is not initialized";return result;}
    if(!api->IsGameThread()){result.error="Wardrobe snapshots require the Game dispatcher";return result;}
    result.available=ready;result.active=enabled;result.selection_count=selection.empty()?0u:1u;
    result.error=ready?operation_error:bind_error;if(!ready)return result;
    try{
        auto* player=CurrentPlayer();if(!player)return result;auto player_root=Hold(player);
        auto unlocks=Hold(ReadRef(player,b.unlock_field), "MyPlayerData.unlockedClothes");
        const auto unlocked=Value<int>(Call(unlocks->Get(),"get_Count",{},"System.Int32"));
        if(unlocked<0||unlocked>65536)Fail("Wardrobe unlocked count exceeds recovered table limit");
        result.unlocked_count=static_cast<unsigned>(unlocked);
        if(!clothing_catalog_known) ClothingIds();
        result.clothing_count=clothing_catalog_count;
        result.counts_known=true;
    }catch(const std::exception& e){
        if(!result.error.empty())result.error+=" | ";
        result.error+="Wardrobe counts failed | ";result.error+=e.what();
    }
    return result;
}
bool Available(std::string_view key) { return Owns(key) && ready; }
std::string Reason(std::string_view key) {
    if (!Owns(key)) return "Unknown wardrobe feature";
    return ready ? operation_error : bind_error;
}
bool NeedsPacketHook() { return enabled; }
bool Set(std::string_view key, double value, std::string& error) {
    error.clear();
    if (key != "unlockWardrobe") { error = "Unknown wardrobe setting";return false; }
    if (value == 0){const bool result=Deactivate(error);return result;}
    try {
        RequireGame(); if (!ready) Fail(bind_error);
        if(restore_pending){Restore(true);restore_pending=false;}
        ApplyPendingLegacy();
        InstallTrackingHooks();
        enabled = true;
        StartCurrent(); operation_error.clear();return true;
    } catch (const std::exception& e) {
        error = "Wardrobe enable failed | "; error += e.what(); enabled = false;
        try { Restore(true);restore_pending=false; } catch (const std::exception& restore) { restore_pending=true;error += "; restore: "; error += restore.what(); }
        operation_error = error;return false;
    }
}
bool Action(std::string_view key, std::string& error) {
    error.clear();
    if (key != "restoreWardrobe") { error = "Unknown wardrobe action";return false; }
    const bool result=ClearSelections(error);return result;
}
void Tick() {
    if ((!enabled&&!restore_pending&&!legacy_apply_pending) || !ready || GetTickCount64() < next_tick) return;
    next_tick = GetTickCount64() + 1500;
    try {
        RequireGame();
        if(restore_pending){Restore(true);restore_pending=false;}
        ApplyPendingLegacy();
        if(enabled) {
            StartCurrent();
            // Server sync replaces wardrobe data without requesting a model change.
            // Reapply the local data without resetting the live formation's actions and buffs.
            if(reapply_pending&&!selection.empty()){auto clothes=Deserialize(selection);Apply(clothes->Get(),false);reapply_pending=false;}
        }
        if(!snapshot||!snapshot->ownership_failed)operation_error.clear();
    } catch (const std::exception& e) {
        operation_error=e.what();restore_pending=bool(snapshot);
    }
}

bool Stop(std::string& error) {
    if(!Deactivate(error))return false;
    if(!sync_hook.Remove(error)||!populate_hook.Remove(error))return false;
    original_sync=original_populate=nullptr;reapply_pending=false;
    b={};ready=false;api=nullptr;next_tick=0;restore_pending=false;clothing_catalog_known=false;clothing_catalog_count=0;
    bind_error="Wardrobe is stopped";operation_error.clear();return true;
}

bool HandlePacket(ManagedObject* packet, ManagedObject* proto, std::string& error) {
    error.clear();
    if (!enabled || !ready) return false;
    bool claimed = proto && api->object_get_class(proto) == b.clothes;
    bool completion_attempted{};
    try {
        RequireGame();
        const auto id = Value<std::uint16_t>(Call(b.msg_id, packet));
        if (id != b.clothes_msg && id != b.preset_msg) return false;
        claimed = true;
        if (id == b.clothes_msg) {
            if (!proto || api->object_get_class(proto) != b.clothes) Fail("Wardrobe packet is not ClothesInfo");
            StartCurrent();
            auto independent = DeepClone(proto); // Network messages are pooled and Reset after callback.
            auto serialized = Serialize(independent->Get());
            Apply(independent->Get());
            selection = std::move(serialized);
            legacy_apply_pending=false;legacy_export_pending=true;
            try{legacy_player=CaptureLegacyPlayer(independent->Get());legacy_player_known=true;legacy_export_pending=false;}catch(const std::exception&){}
        }
        // Original behavior: 5023 and 9816 finish locally with callback(0, null).
        completion_attempted=true;
        if (!world::CompletePacket(packet, nullptr, 0, error)) Fail(error);
        operation_error.clear();
        return true;
    } catch (const std::exception& e) {
        error=e.what();
        if(claimed&&!completion_attempted){
            std::string callback_error;
            if(!world::CompletePacket(packet,nullptr,1,callback_error)){error+="; callback: ";error+=callback_error;}
        }
        operation_error=error;
        return claimed; // Never forward a claimed local wardrobe request on failure.
    }
}
std::string SaveSelections() {
    Json document={{"version",1},{"clothesProto",selection}};
    if(legacy_player_known){document["legacyPlayer"]=legacy_player;document["legacyPending"]=legacy_apply_pending;}
    return document.dump();
}
bool LoadSelections(std::string_view text, std::string& error) {
    error.clear();
    try {
        const auto parsed = Json::parse(text);
        if (!parsed.is_object() || parsed.value("version", 0) != 1 ||
            !parsed.contains("clothesProto") || !parsed["clothesProto"].is_string())
            Fail("Invalid wardrobe selection document");
        auto value = parsed["clothesProto"].get<std::string>();
        // Config is untrusted input; bound protobuf size before any managed allocation.
        if (value.size() > 1024 * 1024 || value.size() % 4 != 0 ||
            value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != std::string::npos)
            Fail("Invalid wardrobe protobuf encoding");
        Json record={{"meta",nullptr},{"parts",Json::array()}};const bool has_record=parsed.contains("legacyPlayer");
        if(has_record)record=NativePlayer(parsed.at("legacyPlayer"));
        if(parsed.contains("legacyPending")&&!parsed.at("legacyPending").is_boolean())Fail("Invalid legacy wardrobe pending flag");
        selection = std::move(value); // Loading never changes live game state.
        legacy_player=std::move(record);legacy_player_known=has_record;legacy_apply_pending=has_record&&parsed.value("legacyPending",!legacy_player.at("parts").empty());legacy_export_pending=false;
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
bool ValidateSkinRecords(std::string_view source,std::string& error){
    error.clear();try{NativePlayer(Json::parse(source).at("player"));return true;}catch(const std::exception& e){error=e.what();return false;}
}
bool ImportSkinRecords(std::string_view source,std::string& error){
    error.clear();try{
        if(api&&!api->IsGameThread())Fail("Wardrobe record import requires the Game dispatcher");
        auto record=NativePlayer(Json::parse(source).at("player"));
        legacy_player=std::move(record);legacy_player_known=true;legacy_apply_pending=true;legacy_export_pending=false;next_tick=0;return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool ExportSkinRecords(std::string& document,std::string& error){
    error.clear();document.clear();try{
        if(api&&!api->IsGameThread())Fail("Wardrobe record export requires the Game dispatcher");
        if(legacy_export_pending||(!legacy_player_known&&!selection.empty())){
            RequireGame();if(!ready)Fail(bind_error);auto clothes=Deserialize(selection);legacy_player=CaptureLegacyPlayer(clothes->Get());legacy_player_known=true;legacy_export_pending=false;
        }
        document=Json{{"player",legacy_player_known?legacy_player:Json{{"meta",nullptr},{"parts",Json::array()}}}}.dump();return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool ClearSelections(std::string& error){
    error.clear();try{
        if(api&&!api->IsGameThread())Fail("Wardrobe record cleanup requires the Game dispatcher");
        selection.clear();legacy_player={{"meta",nullptr},{"parts",Json::array()}};legacy_player_known=true;legacy_apply_pending=false;legacy_export_pending=false;
        if(snapshot){RequireGame();restore_pending=true;Restore(true);restore_pending=false;}
        if(enabled){RequireGame();if(CurrentPlayer())StartCurrent();}
        operation_error.clear();return true;
    }catch(const std::exception& e){operation_error=error=e.what();return false;}
}
}
