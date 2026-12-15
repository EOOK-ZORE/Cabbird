// Included inside BuffTools' implementation namespace. Game-domain readers
// publish text snapshots; Draw never holds or invokes a managed object.
std::string SubstituteFormula(std::string_view expression, const std::vector<std::int32_t>& values) {
    std::string output;
    for (std::size_t i = 0; i < expression.size();) {
        const auto start = i;
        const auto identifier = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
        if (!identifier(expression[i])) { output += expression[i++]; continue; }
        while (i < expression.size() && identifier(expression[i])) ++i;
        const auto token = expression.substr(start, i - start);
        if (token.size() == 1 && token[0] >= 'A' && token[0] <= 'Z' &&
            (!start || expression[start - 1] != '.') && static_cast<std::size_t>(token[0] - 'A') < values.size()) {
            const auto value = values[token[0] - 'A'];
            output += value < 0 ? "(" + std::to_string(value) + ")" : std::to_string(value);
        } else output += token;
    }
    return output;
}
std::optional<double> ConstantFormulaValue(std::string expression) {
    // Only arithmetic constants are evaluated. Native IF/functions, attributes,
    // levels and layer references remain expressions with their real context.
    struct Parser {
        const char* p;
        bool valid{true};
        void Space() { while (std::isspace(static_cast<unsigned char>(*p))) ++p; }
        double Atom() {
            Space();
            if (*p == '+' || *p == '-') { const auto op = *p++; const auto value = Atom(); return op == '-' ? -value : value; }
            if (*p == '(') { ++p; const auto value = Sum(); Space(); if (*p != ')') valid = false; else ++p; return value; }
            char* end{};
            const auto value = std::strtod(p, &end);
            if (end == p) valid = false;
            p = end;
            return value;
        }
        double Product() {
            auto value = Atom();
            for (Space(); valid && (*p == '*' || *p == '/'); Space()) {
                const auto op = *p++; const auto next = Atom();
                if (op == '/' && next == 0) { valid = false; break; }
                value = op == '*' ? value * next : value / next;
            }
            return value;
        }
        double Sum() {
            auto value = Product();
            for (Space(); valid && (*p == '+' || *p == '-'); Space()) {
                const auto op = *p++; const auto next = Product();
                value = op == '+' ? value + next : value - next;
            }
            return value;
        }
    } parser{expression.c_str()};
    const auto value = parser.Sum(); parser.Space();
    return parser.valid && !*parser.p && std::isfinite(value) ? std::optional(value) : std::nullopt;
}
std::string DetailNumber(double value) {
    char text[64]{};
    std::snprintf(text, sizeof(text), "%.6g", value);
    return text;
}
std::string NativeLabel(Context& c, std::string_view name) {
    std::string key = "effect.enum.";
    for (const auto ch : name) {
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') return std::string(name);
        key += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return c.text.Text(key, name);
}
std::string PrettyFormula(Context& c, std::string_view formula) {
    std::string result;
    for (std::size_t i = 0; i < formula.size();) {
        if (!std::isalpha(static_cast<unsigned char>(formula[i])) && formula[i] != '_') { result += formula[i++]; continue; }
        const auto start = i++;
        while (i < formula.size() && (std::isalnum(static_cast<unsigned char>(formula[i])) || formula[i] == '_')) ++i;
        result += NativeLabel(c, formula.substr(start, i - start));
    }
    return result;
}
Object* DetailObject(const Runtime& runtime, Object* boxed, const char* name, const char* type) {
    Object* result{};
    const auto getter = "get_" + std::string(name);
    auto* data = boxed ? static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(boxed)) : nullptr;
    return data && runtime.Invoke(ObjectMethod(runtime, boxed, getter.c_str(), type), data, nullptr, &result) ? result : nullptr;
}
template<class T> bool DetailValue(const Runtime& runtime, Object* boxed, const char* name, const char* type, T& value) {
    const auto getter = "get_" + std::string(name);
    auto* data = boxed ? static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(boxed)) : nullptr;
    return data && InvokeValue(runtime, ObjectMethod(runtime, boxed, getter.c_str(), type), data, nullptr, value);
}
std::string DetailString(const Runtime& runtime, Object* boxed, const char* name) {
    return runtime.ReadString(DetailObject(runtime, boxed, name, "System.String")).value_or("");
}
std::string DetailEnum(Context& c, const Runtime& runtime, Object* boxed, const char* name, const char* type) {
    auto* value = DetailObject(runtime, boxed, name, type);
    if (!value) return {};
    const auto& api = runtime.Functions();
    auto* enumType = api.il2cpp_type_get_object(api.il2cpp_class_get_type(api.il2cpp_object_get_class(value)));
    void* args[]{enumType, value, api.il2cpp_string_new("G")};
    Object* result{};
    return runtime.Invoke(c.enumName, nullptr, args, &result) ? runtime.ReadString(result).value_or("") : "";
}
std::string DetailNativeEnum(Context& c, const Runtime& runtime, Object* boxed, const char* name) {
    const auto getter = "get_" + std::string(name);
    const auto* method = boxed ? runtime.FindMethodBySignature(runtime.Functions().il2cpp_object_get_class(boxed), getter.c_str(), {}) : nullptr;
    const auto type = method ? runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(method)) : "";
    return type.empty() ? std::string{} : DetailEnum(c, runtime, boxed, name, type.c_str());
}
Object* DetailArrayItem(const Runtime& runtime, Object* array, std::int32_t index, const char* type) {
    Object* item{};
    void* args[]{&index};
    auto* data = array ? static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(array)) : nullptr;
    return data && runtime.Invoke(ObjectMethod(runtime, array, "get_Item", type, {"System.Int32"}), data, args, &item) ? item : nullptr;
}
std::int32_t DetailCount(Context& c, const Runtime& runtime, Object* array) {
    std::int32_t count{};
    if (!array || !ConfigArrayCount(runtime, array, count) || count < 0) { c.detailBuilding.partial = true; return 0; }
    if (count > kMaxElementRead) c.detailBuilding.partial = true;
    return std::min(count, kMaxElementRead);
}
std::vector<std::int32_t> DetailIntegers(Context& c, const Runtime& runtime, Object* boxed, const char* name) {
    std::vector<std::int32_t> result;
    auto* array = DetailObject(runtime, boxed, name, "Azur.Core.Collection.ConfigArray<System.Int32>");
    const auto count = DetailCount(c, runtime, array);
    for (std::int32_t i = 0; i < count; ++i) {
        auto* item = DetailArrayItem(runtime, array, i, "System.Int32");
        if (!item) { c.detailBuilding.partial = true; break; }
        result.push_back(*static_cast<std::int32_t*>(runtime.Functions().il2cpp_object_unbox(item)));
    }
    return result;
}
Object* DetailTableRow(const Runtime& runtime, const char* name, std::int32_t id) {
    const auto table = std::string(name) + "Table";
    const auto result = std::string("Azur.Gameplay.Table.") + name;
    const auto* method = runtime.FindMethodBySignature(runtime.FindClassAnyImage("Azur.Gameplay.Table", table.c_str()),
        "GetData", {"System.Int32", "System.Boolean"});
    std::uint32_t flags{};
    if (!method || !(runtime.Functions().il2cpp_method_get_flags(method, &flags) & 0x10U) ||
        runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(method)) != result) return nullptr;
    bool errors = false;
    void* args[]{&id, &errors};
    Object* value{};
    return runtime.Invoke(method, nullptr, args, &value) ? value : nullptr;
}
std::string DetailFormula(const Runtime& runtime, std::int32_t id) {
    auto* row = id > 0 ? DetailTableRow(runtime, "TDElementFormula", id) : nullptr;
    std::int32_t actual{};
    if (!row || !DetailValue(runtime, row, "id", "System.Int32", actual) || actual != id) return {};
    return DetailString(runtime, row, "functionOutput");
}
void DetailLine(Context& c, const char* key, const char* english, std::initializer_list<std::string_view> args) {
    c.detailBuilding.lines.push_back(cabbird::plugins::Format(c.text, key, english, args));
}
std::string DetailTargets(Context& c, const Runtime& runtime, Object* boxed) {
    std::int64_t mask{};
    if (!DetailValue(runtime, boxed, "affectedEntityTypeData", "System.Int64", mask)) return {};
    if (!mask) return c.text.Text("target.unrestricted", "Unrestricted entity types");
    const char* keys[]{"target.hero", "target.pet", "target.kibo", "target.mount", "target.monster"};
    const char* labels[]{"Hero", "Companion", "Kibo battle entity", "Mount", "Monster"};
    std::string result;
    for (std::size_t i = 0; i < c.targetTypes.size(); ++i) {
        bool allowed{};
        if (TargetAllowed(c, runtime, c.targetTypes[i], mask, allowed) && allowed) {
            if (!result.empty()) result += " / ";
            result += c.text.Text(keys[i], labels[i]);
        }
    }
    return result.empty() ? c.text.Text("target.other", "Other entity types") : result;
}
void DetailOutput(Context& c, const Runtime& runtime, std::int32_t id, const std::vector<std::int32_t>& params,
                  std::string_view role, bool percentage = false) {
    if (id <= 0) return;
    const auto formula = DetailFormula(runtime, id);
    if (formula.empty()) {
        const auto number = std::to_string(id);
        DetailLine(c, "effect.formula-missing", "{0}: formula #{1} is unavailable", {role, number});
        c.detailBuilding.partial = true;
        return;
    }
    const auto substituted = SubstituteFormula(formula, params);
    const auto pretty = PrettyFormula(c, substituted);
    if (const auto value = ConstantFormulaValue(substituted)) {
        const auto number = DetailNumber(percentage ? *value * 100. : *value);
        if (percentage) DetailLine(c, "effect.percent", "Attribute percentage change per application: {0}%; calculation: ({1}) * 100", {number, pretty});
        else DetailLine(c, "effect.value", "{0}: {1} (native units); calculation: {2}", {role, number, pretty});
    } else {
        const auto expression = percentage ? "(" + pretty + ") * 100 (percent)" : pretty;
        DetailLine(c, "effect.dynamic", "{0}: {1} (depends on attributes, levels, layers or events)", {role, expression});
    }
}
void EndDetails(Context& c, const Runtime& runtime) {
    for (const auto& task : c.detailTasks) if (task.config) runtime.Functions().il2cpp_gchandle_free(task.config);
    c.detailTasks.clear();
}
void QueueDetail(Context& c, const Runtime& runtime, Object* config, std::string condition) {
    if (!config) { c.detailBuilding.partial = true; return; }
    std::int32_t pointer{};
    if (!ReadField(runtime, config, "pointerOffset", "System.Int32", &pointer) || pointer <= 0) {
        c.detailBuilding.partial = true; return;
    }
    const auto key = std::make_pair(pointer, condition);
    if (std::find(c.detailSeen.begin(), c.detailSeen.end(), key) != c.detailSeen.end()) return;
    if (c.detailSeen.size() >= 64) { c.detailBuilding.partial = true; return; }
    const auto handle = runtime.Functions().il2cpp_gchandle_new(config, false);
    if (!handle) { c.detailBuilding.partial = true; return; }
    c.detailSeen.push_back(key);
    c.detailTasks.push_back({handle, std::move(condition)});
}
void DetailChildren(Context& c, const Runtime& runtime, Object* boxed, const char* name,
                    bool uid, const std::string& condition) {
    const auto type = uid ? "Azur.Core.MMap.UObjectId" : "System.Int32";
    const auto arrayType = std::string("Azur.Core.Collection.ConfigArray<") + type + ">";
    const auto getter = "get_" + std::string(name);
    if (!ObjectMethod(runtime, boxed, getter.c_str(), arrayType.c_str())) return;
    auto* array = DetailObject(runtime, boxed, name, arrayType.c_str());
    const auto count = DetailCount(c, runtime, array);
    const auto* resolve = uid ? runtime.FindMethodBySignature(runtime.FindClassAnyImage(kConfigNamespace, "ConfigUObjectTable"),
        "GetConfigObject", {"Azur.Core.MMap.UObjectId"}) : c.getConfig;
    std::uint32_t flags{};
    if (!resolve || !(runtime.Functions().il2cpp_method_get_flags(resolve, &flags) & 0x10U) ||
        runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(resolve)) != "Azur.Core.MMap.ConfigObject") {
        if (count) c.detailBuilding.partial = true;
        return;
    }
    if (count > kMaxElementRead) c.detailBuilding.partial = true;
    for (std::int32_t i = 0; i < std::min(count, kMaxElementRead); ++i) {
        auto* value = DetailArrayItem(runtime, array, i, type);
        void* args[]{value ? runtime.Functions().il2cpp_object_unbox(value) : nullptr};
        Object* config{};
        if (!args[0] || !runtime.Invoke(resolve, nullptr, args, &config)) c.detailBuilding.partial = true;
        else QueueDetail(c, runtime, config, condition);
    }
}
void DescribeConditions(Context& c, const Runtime& runtime, Object* boxed, const char* name, const char* itemType) {
    const auto type = std::string("Azur.Core.Collection.ConfigArray<") + itemType + ">";
    const auto count = DetailCount(c, runtime, DetailObject(runtime, boxed, name, type.c_str()));
    if (!count) return;
    const auto number = std::to_string(count);
    DetailLine(c, "effect.conditions", "Requires {0} configured condition(s); detailed checks are not fully decoded", {number});
    const auto combine = DetailNativeEnum(c, runtime, boxed, "conditionOperate");
    if (!combine.empty()) {
        const auto label = NativeLabel(c, combine);
        DetailLine(c, "effect.condition-combine", "Condition combination: {0}", {label});
    }
    if (std::string_view(itemType) == "Azur.Core.MMap.ConfigChangePropertyConditionData") {
        for (std::int32_t i = 0; i < count; ++i) {
            auto* condition = DetailArrayItem(runtime, DetailObject(runtime, boxed, name, type.c_str()), i, itemType);
            if (!condition) { c.detailBuilding.partial = true; continue; }
            auto kind = DetailNativeEnum(c, runtime, condition, "conditionType");
            if (kind.empty()) { c.detailBuilding.partial = true; kind = c.text.Text("effect.condition-unknown", "Undecoded configured condition"); }
            std::string description = NativeLabel(c, kind);
            for (const auto* field : {"elementTag", "entityElementalType", "skillTag", "targetType", "subConditionType_Element"}) {
                const auto value = DetailNativeEnum(c, runtime, condition, field);
                if (!value.empty()) description += ", " + NativeLabel(c, value);
            }
            for (const auto* field : {"skillId", "maxChangeCount", "elementId", "targetMonsterTypeMask"}) {
                std::int32_t value{};
                if (DetailValue(runtime, condition, field, "System.Int32", value) && value) description += ", " + std::string(field) + "=" + std::to_string(value);
            }
            DetailLine(c, "effect.condition-detail", "Condition: {0}", {description});
        }
    }
    // ConditionList operands depend on the trigger, so retain their raw values
    // and mark their interpretation incomplete instead of implying certainty.
    if (std::string_view(itemType) == "UnityEngine.Vector3Int") {
        auto* values = DetailObject(runtime, boxed, name, type.c_str());
        for (std::int32_t i = 0; i < count; ++i) {
            auto* tuple = DetailArrayItem(runtime, values, i, itemType);
            std::int32_t x{}, y{}, z{};
            if (!tuple || !DetailValue(runtime, tuple, "x", "System.Int32", x) ||
                !DetailValue(runtime, tuple, "y", "System.Int32", y) || !DetailValue(runtime, tuple, "z", "System.Int32", z)) {
                c.detailBuilding.partial = true; continue;
            }
            const auto raw = std::to_string(x) + ", " + std::to_string(y) + ", " + std::to_string(z);
            DetailLine(c, "effect.raw-condition", "Raw condition data (x, y, z): {0}", {raw});
        }
    }
    c.detailBuilding.partial = true;
}
void DescribeProperty(Context& c, const Runtime& runtime, Object* boxed, std::int32_t formula,
                      const std::vector<std::int32_t>& params) {
    // Nested type spelling is supplied by IL2CPP, so resolve its getter's exact
    // observed return name instead of relying on '/' versus '+'.
    const auto category = DetailNativeEnum(c, runtime, boxed, "changeType");
    const auto attribute = DetailNativeEnum(c, runtime, boxed,
        category == "PlayerProperty" ? "playerProperty" : category == "SpacialProperty" ? "specialPropertyType" : "attributeID");
    const auto calculate = DetailNativeEnum(c, runtime, boxed, "calculateType");
    const bool battle = category == "BattleProperty";
    const auto label = NativeLabel(c, attribute);
    const auto mode = battle ? NativeLabel(c, calculate) : c.text.Text("effect.native-operation", "Native property handler");
    if (!attribute.empty()) DetailLine(c, "effect.property", "Attribute: {0}; operation: {1}", {label, mode});
    const auto role = c.text.Text(battle ? "effect.amount" : "effect.configured-output",
        battle ? "Amount per application" : "Configured output before the native property handler");
    if (!battle) c.detailBuilding.partial = true;
    DetailOutput(c, runtime, formula, params, role, battle && calculate == "Percentage");
}
void DescribeElement(Context& c, const Runtime& runtime, Object* config, const std::string& condition) {
    auto* data = config ? static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(config)) : nullptr;
    bool valid{};
    if (!data || !InvokeValue(runtime, c.configValid, data, nullptr, valid) || !valid) { c.detailBuilding.partial = true; return; }
    Object* view{};
    void* args[]{data};
    if (!runtime.Invoke(c.readInterface, nullptr, args, &view) || !view) { c.detailBuilding.partial = true; return; }
    auto* viewData = static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(view));
    struct Release {
        Context& c; const Runtime& runtime; Object* value;
        ~Release() { Object* ignored{}; static_cast<void>(runtime.Invoke(c.disposeInterface, value, nullptr, &ignored)); }
    } release{c, runtime, viewData};
    Object* boxed{};
    if (!viewData || !ReadField(runtime, view, "_value", "System.Object", &boxed) || !boxed) { c.detailBuilding.partial = true; return; }
    const auto type = runtime.TypeName(runtime.Functions().il2cpp_class_get_type(runtime.Functions().il2cpp_object_get_class(boxed)));
    std::int32_t id{};
    if (!DetailValue(runtime, boxed, "elementConfigId", "System.Int32", id)) { c.detailBuilding.partial = true; return; }
    const auto elementName = DetailString(runtime, boxed, "elementName"), description = DetailString(runtime, boxed, "describe");
    const auto number = std::to_string(id);
    if (id != c.detailBuilding.id || !condition.empty()) DetailLine(c, "effect.linked", "Linked effect: {0} [#{1}]", {elementName, number});
    if (!condition.empty()) DetailLine(c, "effect.condition", "When: {0}", {condition});
    const auto catalog = c.catalog.load();
    const auto* display = FindEntry(catalog.get(), id);
    if (!description.empty() && (id != c.detailBuilding.id || !display || description != display->description))
        c.detailBuilding.lines.push_back(description);
    const auto kind = DetailNativeEnum(c, runtime, boxed, "elementType");
    if (!kind.empty()) {
        const auto label = NativeLabel(c, kind);
        DetailLine(c, "effect.kind", "Effect type: {0}", {label});
    }
    const auto targets = DetailTargets(c, runtime, boxed);
    if (!targets.empty()) DetailLine(c, "effect.targets", "Effect recipients: {0}", {targets});
    std::int32_t time{};
    if (DetailValue(runtime, boxed, "time", "System.Int32", time) && time > 0) {
        const auto seconds = DetailNumber(time / 1000.);
        DetailLine(c, "effect.duration", "Configured duration: {0} s", {seconds});
    }
    const auto params = DetailIntegers(c, runtime, boxed, "functionParams"), integers = DetailIntegers(c, runtime, boxed, "baseIntParams");
    for (const auto* property : {"specialElementType", "immuneType", "elementImmuneType", "recoverType"}) {
        const auto value = DetailNativeEnum(c, runtime, boxed, property);
        if (!value.empty()) {
            const auto label = NativeLabel(c, value);
            DetailLine(c, "effect.kind", "Effect type: {0}", {label});
        }
    }
    if (type == "Azur.Core.MMap.ConfigTChangePropertyElementParams") {
        // JP BuildDefaultConditiuon reads baseIntParams[1] as functionId and
        // BaseElement.functionParams as its inputs, not formulaParams.function_1.
        DescribeConditions(c, runtime, boxed, "defaultConditions", "Azur.Core.MMap.ConfigChangePropertyConditionData");
        if (integers.size() < 2) c.detailBuilding.partial = true;
        DescribeProperty(c, runtime, boxed, integers.size() > 1 ? integers[1] : 0, params);
        auto* branches = DetailObject(runtime, boxed, "changePeopertyConditionArrayDatas",
            "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.ConfigChangePeopertyConditionArrayData>");
        const auto count = DetailCount(c, runtime, branches);
        for (std::int32_t i = 0; i < count; ++i) {
            auto* branch = DetailArrayItem(runtime, branches, i, "Azur.Core.MMap.ConfigChangePeopertyConditionArrayData");
            auto* property = DetailObject(runtime, branch, "changeProperty", "Azur.Core.MMap.ConfigChangePropertyInfo");
            std::int32_t function{};
            if (!property || !DetailValue(runtime, property, "functionId", "System.Int32", function)) { c.detailBuilding.partial = true; continue; }
            const auto index = std::to_string(i + 1);
            DetailLine(c, "effect.property-branch", "Conditional attribute branch {0}", {index});
            DescribeConditions(c, runtime, branch, "conditions", "Azur.Core.MMap.ConfigChangePropertyConditionData");
            DescribeProperty(c, runtime, property, function, DetailIntegers(c, runtime, property, "functionParams"));
        }
    } else {
        if (type != "Azur.Core.MMap.ConfigTBuffElementParams") c.detailBuilding.partial = true;
        auto* formula = DetailObject(runtime, boxed, "formulaParams", "Azur.Core.MMap.ConfigFormulaParams");
        std::int32_t first{}, second{};
        if (formula && DetailValue(runtime, formula, "isValidConfig", "System.Boolean", valid) && valid) {
            static_cast<void>(DetailValue(runtime, formula, "function_1", "System.Int32", first));
            static_cast<void>(DetailValue(runtime, formula, "function_2", "System.Int32", second));
            DetailOutput(c, runtime, first, params, c.text.Text("effect.function1", "Configured effect formula 1"));
            DetailOutput(c, runtime, second, params, c.text.Text("effect.function2", "Configured effect formula 2"));
        }
    }
    if (!params.empty()) {
        std::string values;
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (!values.empty()) values += ", ";
            values += (i < 26 ? std::string(1, static_cast<char>('A' + i)) : "[" + std::to_string(i) + "]") + "=" + std::to_string(params[i]);
        }
        DetailLine(c, "effect.parameters", "Configured inputs: {0}", {values});
    }
    for (const auto* name : {"injectElementList", "notDelElementList"}) DetailChildren(c, runtime, boxed, name, false, condition);
    for (const auto* name : {"injectElementDataList", "notDelElementDataList"}) DetailChildren(c, runtime, boxed, name, true, condition);
    auto* branches = DetailObject(runtime, boxed, "conditionElements", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.ConfigConditionElement>");
    const auto count = type == "Azur.Core.MMap.ConfigTBuffElementParams" ? DetailCount(c, runtime, branches) : 0;
    for (std::int32_t i = 0; i < count; ++i) {
        auto* branch = DetailArrayItem(runtime, branches, i, "Azur.Core.MMap.ConfigConditionElement");
        if (!branch) { c.detailBuilding.partial = true; continue; }
        DescribeConditions(c, runtime, branch, "ConditionList", "UnityEngine.Vector3Int");
        const auto when = DetailEnum(c, runtime, branch, "ConditionType", "Lens.Gameplay.Modules.BigWorld.EElementTriggerConditionType");
        const auto label = condition.empty() ? NativeLabel(c, when) : condition + " / " + NativeLabel(c, when);
        DetailChildren(c, runtime, branch, "Elements", true, label);
        DetailChildren(c, runtime, branch, "NoDelElements", true, label);
    }
}
void DetailsStep(Context& c, const Runtime& runtime) {
    if (const auto id = c.detailRequested.exchange(0); id > 0) {
        EndDetails(c, runtime);
        c.detailBuilding = {}; c.detailBuilding.id = id; c.detailSeen.clear();
        Object* config{};
        auto value = id;
        void* args[]{&value};
        if (runtime.Invoke(c.getConfig, nullptr, args, &config)) QueueDetail(c, runtime, config, {});
        else c.detailBuilding.partial = true;
    }
    if (!c.detailBuilding.id || c.detailBuilding.complete) return;
    // One config per frame keeps selection changes independent of catalog size.
    if (!c.detailTasks.empty()) {
        auto task = std::move(c.detailTasks.back()); c.detailTasks.pop_back();
        struct Release { const Runtime& runtime; CabbirdIl2CppGCHandleV1 handle;
            ~Release() { runtime.Functions().il2cpp_gchandle_free(handle); }
        } release{runtime, task.config};
        try { DescribeElement(c, runtime, runtime.Functions().il2cpp_gchandle_get_target(task.config), task.condition); }
        catch (...) { c.detailBuilding.partial = true; }
    }
    c.detailBuilding.complete = c.detailTasks.empty();
    c.details.store(std::make_shared<const BuffDetails>(c.detailBuilding));
}
