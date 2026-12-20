// Runtime start-up and method hooks.
#include "runtime.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "../../third_party/minhook/include/MinHook.h"
#include "../core/config.h"
#include "../core/framework.h"
#include "../core/navigation.h"
#include "../core/psych.h"
#include "../core/skip.h"
#include "il2cpp_api.h"
#include "unity.h"
#include "unity_ui.h"

#ifndef LTM_VERSION
#define LTM_VERSION "0.0.0-dev"
#endif

namespace ltm {
namespace {

using engine::invoke;
using engine::method;
using il2cpp::Class;
using il2cpp::MethodInfo;
using il2cpp::Object;

// --- log --------------------------------------------------------------------------

class FileLog : public Log {
  public:
    bool open(const std::wstring &path) {
        // One previous log is kept; the log never grows across sessions (FR-RT-8).
        std::wstring previous = path + L".1";
        DeleteFileW(previous.c_str());
        MoveFileW(path.c_str(), previous.c_str());
        file_ = _wfopen(path.c_str(), L"wb");
        return file_ != nullptr;
    }
    void set_debug(bool debug) { debug_ = debug; }
    bool debug() const { return file_ && debug_; }
    void write(Level level, const std::string &message) override {
        if (!file_ || (level == Level::Debug && !debug_)) return;
        // Cap the size within a session too.
        if (written_ > 4 * 1024 * 1024) return;
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &now);
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
        static const char *const names[] = {"DEBUG", "INFO", "WARN", "ERROR"};
        int n = std::fprintf(file_, "%s %s %s\n", stamp, names[static_cast<int>(level)], message.c_str());
        if (n > 0) written_ += static_cast<size_t>(n);
        std::fflush(file_);
    }

  private:
    FILE *file_ = nullptr;
    bool debug_ = false;
    size_t written_ = 0;
};

FileLog g_log;
std::unique_ptr<Runtime> g_runtime;
std::unique_ptr<engine::UnityClasses> g_classes;
std::unique_ptr<engine::UnityUi> g_ui;
bool g_busy = false;
// Game actions a callback asks for, run right after it returns (outside
// `guarded`), so the hooks the game reaches while doing them still run.
std::vector<std::function<void()>> g_deferred;
uint64_t g_frames = 0;

std::string narrow(const std::wstring &w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

bool read_file(const std::wstring &path, std::string &out) {
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char buffer[4096];
    size_t n;
    while ((n = std::fread(buffer, 1, sizeof(buffer), f)) > 0 && out.size() < 1024 * 1024) out.append(buffer, n);
    std::fclose(f);
    return true;
}

// Runs a callback from a hook: on the main thread, never re-entrant, and no
// error ever propagates into the game (FR-RT-7).
template <typename F>
void guarded(F &&f) {
    if (g_busy || !g_runtime || !g_ui) return;
    g_busy = true;
    try {
        f();
    } catch (const std::exception &e) {
        g_log.write(Level::Error, std::string("unexpected error in hook: ") + e.what());
    } catch (...) {
        g_log.write(Level::Error, "unexpected error in hook");
    }
    try {
        g_ui->end_call();
    } catch (...) {
    }
    g_busy = false;
    if (g_deferred.empty()) return;
    std::vector<std::function<void()>> actions;
    actions.swap(g_deferred);
    for (auto &a : actions) {
        try {
            a();
        } catch (const std::exception &e) {
            g_log.write(Level::Error, std::string("unexpected error in a deferred action: ") + e.what());
        } catch (...) {
            g_log.write(Level::Error, "unexpected error in a deferred action");
        }
    }
}

// --- hooks --------------------------------------------------------------------

// Detour shapes, by managed signature. IL2CPP passes the MethodInfo last.
enum class Shape {
    Instance0,
    InstanceStr1,
    InstanceRet0,
    InstanceRetStr2,
    InstanceRetStr3,
    Static0,
    InstanceInt1,
    InstanceRetFilter0,
    InstanceStrRetBool,
    InstanceObj1
};

using Handler = std::function<void(Object *self)>;
// Returns true to skip the original method (and the other handlers) for `self`.
using Skip = std::function<bool(Object *self)>;
// Replaces a method's result (InstanceRetFilter0 only).
using Filter = std::function<Object *(Object *self, Object *result)>;
using String = il2cpp::String;
// The original of a `bool Method(string)` instance method.
using BoolOriginal = bool (*)(Object *self, String *arg, const MethodInfo *mi);
// Replaces a `bool Method(string)` result (InstanceStrRetBool only). It runs
// for every call, outside `guarded`: keep the common path free of engine calls.
using BoolFilter = std::function<bool(Object *self, String *arg, bool result, BoolOriginal original, const MethodInfo *mi)>;

struct Slot {
    void *target = nullptr;
    void *original = nullptr;
    Shape shape = Shape::Instance0;
    std::vector<Handler> prefix, postfix;
    std::vector<Skip> skip;
    std::vector<Filter> filters;
    std::vector<BoolFilter> bool_filters;
};

constexpr int kSlots = 24;
std::array<Slot, kSlots> g_slots;
int g_slot_count = 0;

void run(std::vector<Handler> &handlers, Object *self) {
    if (handlers.empty()) return;
    guarded([&] {
        for (auto &h : handlers) h(self);
    });
}

// Never throws; a failing check doesn't skip.
bool skipped(Slot &s, Object *self) {
    if (s.skip.empty() || !self || !g_ui) return false;
    bool result = false;
    try {
        for (auto &f : s.skip)
            if (f(self)) {
                result = true;
                break;
            }
    } catch (...) {
        result = false;
    }
    if (!g_busy) {
        try {
            g_ui->end_call();
        } catch (...) {
        }
    }
    return result;
}

template <int N>
void d_instance0(Object *self, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    if (skipped(s, self)) return;
    run(s.prefix, self);
    reinterpret_cast<void (*)(Object *, const MethodInfo *)>(s.original)(self, mi);
    run(s.postfix, self);
}
template <int N>
void d_instance_str1(Object *self, String *a, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    run(s.prefix, self);
    reinterpret_cast<void (*)(Object *, String *, const MethodInfo *)>(s.original)(self, a, mi);
    run(s.postfix, self);
}
template <int N>
Object *d_instance_ret0(Object *self, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    run(s.prefix, self);
    Object *r = reinterpret_cast<Object *(*)(Object *, const MethodInfo *)>(s.original)(self, mi);
    run(s.postfix, self);
    return r;
}
template <int N>
Object *d_instance_ret_str2(Object *self, String *a, String *b, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    run(s.prefix, self);
    Object *r = reinterpret_cast<Object *(*)(Object *, String *, String *, const MethodInfo *)>(s.original)(self, a, b, mi);
    run(s.postfix, self);
    return r;
}
template <int N>
Object *d_instance_ret_str3(Object *self, String *a, String *b, String *c, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    run(s.prefix, self);
    Object *r = reinterpret_cast<Object *(*)(Object *, String *, String *, String *, const MethodInfo *)>(s.original)(
        self, a, b, c, mi);
    run(s.postfix, self);
    return r;
}
template <int N>
void d_instance_int1(Object *self, int32_t a, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    if (skipped(s, self)) return;
    run(s.prefix, self);
    reinterpret_cast<void (*)(Object *, int32_t, const MethodInfo *)>(s.original)(self, a, mi);
    run(s.postfix, self);
}
template <int N>
void d_static0(const MethodInfo *mi) {
    Slot &s = g_slots[N];
    run(s.prefix, nullptr);
    reinterpret_cast<void (*)(const MethodInfo *)>(s.original)(mi);
    run(s.postfix, nullptr);
}
template <int N>
Object *d_instance_ret_filter0(Object *self, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    Object *r = reinterpret_cast<Object *(*)(Object *, const MethodInfo *)>(s.original)(self, mi);
    for (auto &f : s.filters) {
        Object *in = r;
        guarded([&] { r = f(self, in); });
    }
    return r;
}
template <int N>
bool d_instance_str_ret_bool(Object *self, String *a, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    auto original = reinterpret_cast<BoolOriginal>(s.original);
    bool r = original(self, a, mi);
    for (auto &f : s.bool_filters) {
        try {
            r = f(self, a, r, original, mi);
        } catch (...) {
        }
    }
    return r;
}
template <int N>
void d_instance_obj1(Object *self, Object *a, const MethodInfo *mi) {
    Slot &s = g_slots[N];
    if (skipped(s, self)) return;
    run(s.prefix, self);
    reinterpret_cast<void (*)(Object *, Object *, const MethodInfo *)>(s.original)(self, a, mi);
    run(s.postfix, self);
}
template <int... I>
void *detour_for(Shape shape, int n, std::integer_sequence<int, I...>) {
    static void *const tables[][kSlots] = {
        {reinterpret_cast<void *>(&d_instance0<I>)...},
        {reinterpret_cast<void *>(&d_instance_str1<I>)...},
        {reinterpret_cast<void *>(&d_instance_ret0<I>)...},
        {reinterpret_cast<void *>(&d_instance_ret_str2<I>)...},
        {reinterpret_cast<void *>(&d_instance_ret_str3<I>)...},
        {reinterpret_cast<void *>(&d_static0<I>)...},
        {reinterpret_cast<void *>(&d_instance_int1<I>)...},
        {reinterpret_cast<void *>(&d_instance_ret_filter0<I>)...},
        {reinterpret_cast<void *>(&d_instance_str_ret_bool<I>)...},
        {reinterpret_cast<void *>(&d_instance_obj1<I>)...},
    };
    return tables[static_cast<int>(shape)][n];
}

// Hooks a managed method. The handler runs before (prefix) or after the
// original; a skip check can suppress the original for some objects (only
// Instance0, InstanceInt1 and InstanceObj1 hooks check it). Methods that the compiler folded
// into one body share a slot.
bool hook(const MethodInfo *m, Shape shape, bool prefix, Handler handler, std::string &error, Skip skip = nullptr,
          Filter filter = nullptr, BoolFilter bool_filter = nullptr) {
    void *target = engine::method_pointer(m);
    if (!target) {
        error = "method has no code";
        return false;
    }
    for (int i = 0; i < g_slot_count; ++i) {
        Slot &s = g_slots[i];
        if (s.target != target) continue;
        if (s.shape != shape) {
            error = "method body shared with an incompatible method";
            return false;
        }
        if (handler) (prefix ? s.prefix : s.postfix).push_back(std::move(handler));
        if (skip) s.skip.push_back(std::move(skip));
        if (filter) s.filters.push_back(std::move(filter));
        if (bool_filter) s.bool_filters.push_back(std::move(bool_filter));
        return true;
    }
    if (g_slot_count == kSlots) {
        error = "too many hooks";
        return false;
    }
    int n = g_slot_count;
    Slot &s = g_slots[n];
    s.target = target;
    s.shape = shape;
    if (handler) (prefix ? s.prefix : s.postfix).push_back(std::move(handler));
    if (skip) s.skip.push_back(std::move(skip));
    if (filter) s.filters.push_back(std::move(filter));
    if (bool_filter) s.bool_filters.push_back(std::move(bool_filter));
    void *detour = detour_for(shape, n, std::make_integer_sequence<int, kSlots>{});
    MH_STATUS st = MH_CreateHook(target, detour, &s.original);
    if (st == MH_OK) st = MH_EnableHook(target);
    if (st != MH_OK) {
        error = std::string("MinHook: ") + MH_StatusToString(st);
        s = Slot{};
        return false;
    }
    ++g_slot_count;
    return true;
}

// --- per-target handlers -----------------------------------------------------------

Comp comp_of(Target t) {
    switch (t) {
        case Target::DialogueBox: return Comp::DialogueBox;
        case Target::TextLog: return Comp::TextLogGUI;
        case Target::ItemMenu: return Comp::ItemMenu;
        case Target::Notification: return Comp::AddItemDisplay;
        case Target::ImageDisplay: return Comp::ImageDisplay;
        case Target::SettingsMenu: return Comp::SettingsMenu;
        case Target::SaveMenu: return Comp::SaveMenu;
        case Target::PsychProfile: return Comp::PsychProfileGUI;
    }
    return Comp::Count;
}

// The detours of the Ret shapes pass a pointer-sized result through; the others
// return nothing, so they may only replace methods that return void.
bool returns_as_shaped(const MethodInfo *m, Shape shape) {
    const il2cpp::Type *t = il2cpp::il2cpp_method_get_return_type(m);
    char *name = t ? il2cpp::il2cpp_type_get_name(t) : nullptr;
    // Copied before freeing: `name` must not be read afterwards.
    std::string type_name = name ? name : "";
    if (name) il2cpp::il2cpp_free(name);
    bool is_void = type_name == "System.Void";
    if (shape == Shape::InstanceStrRetBool) return type_name == "System.Boolean";
    bool ret = shape == Shape::InstanceRet0 || shape == Shape::InstanceRetStr2 || shape == Shape::InstanceRetStr3 ||
               shape == Shape::InstanceRetFilter0;
    return ret ? (t && !is_void) : is_void;
}

// `self` is a component on the instance's root object. Folded method bodies or
// base-class hooks can be reached by other classes, so filter by component.
Handler announce(Target target) {
    return [target](Object *self) {
        if (!self) return;
        // A folded body can be reached with objects that are no components at all.
        if (!engine::is_a(self, g_classes->Component)) return;
        g_log.write(Level::Debug, "hook: " + engine::class_name(self) + " -> target " + std::to_string(static_cast<int>(target)));
        Handle go = g_ui->game_object_of(self);
        if (!go || !g_ui->has(go, comp_of(target))) return;
        g_log.write(Level::Debug, "hook: announcing " + g_ui->name(go));
        g_runtime->on_instance(*g_ui, target, go);
        g_log.write(Level::Debug, "hook: done");
    };
}

// --- debug command file -----------------------------------------------------------
// Maintainer aid for in-game verification: with `[debug] commands = true`,
// lines in TyrionCuthbertImprovementsMod/debug-commands.txt are executed on the
// main thread and the file is deleted. One command per line:
//   call|Namespace.Class.Method|string arg|...
// Static methods are called directly; instance methods on the class's static
// `instance` field. Missing reference arguments are passed as null.
std::wstring g_command_file;
bool g_commands = false;

void dump_classes(const std::string &config_text);

bool debug_commands_enabled(const std::string &config_text) {
    std::istringstream in(config_text);
    std::string section;
    for (std::string line; std::getline(in, line);) {
        std::string flat;
        for (char c : line)
            if (c != ' ' && c != '\t' && c != '\r') flat += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!flat.empty() && flat[0] == '[') section = flat;
        else if (section == "[debug]" && flat == "commands=true") return true;
    }
    return false;
}

void run_command(const std::string &line) {
    std::vector<std::string> parts;
    std::istringstream in(line);
    for (std::string p; std::getline(in, p, '|');) parts.push_back(p);
    if (parts.size() == 2 && parts[0] == "dump") {
        dump_classes("[debug]\ndump_classes = " + parts[1] + "\n");
        return;
    }
    if (parts.size() == 2 && parts[0] == "tree") {
        // tree|Namespace.Class: logs the hierarchy below the first live instance's
        // object (inactive objects included): components, text sizes and rects.
        size_t dot = parts[1].rfind('.');
        std::string ns = dot == std::string::npos ? "" : parts[1].substr(0, dot);
        std::string cls = dot == std::string::npos ? parts[1] : parts[1].substr(dot + 1);
        Class *k = engine::find_class(ns.c_str(), cls.c_str());
        if (!k) throw EngineError("class not found");
        Class *object = engine::find_class("UnityEngine", "Object");
        Class *go_class = engine::find_class("UnityEngine", "GameObject");
        Class *component = engine::find_class("UnityEngine", "Component");
        int32_t include_inactive = 1;  // FindObjectsInactive.Include
        const MethodInfo *find = engine::find_method(object, "FindFirstObjectByType", 2);
        Object *self = find ? invoke(find, nullptr, {engine::type_object(k), &include_inactive})
                            : invoke(method(object, "FindFirstObjectByType", 1, {"System.Type"}), nullptr,
                                     {engine::type_object(k)});
        if (!self) throw EngineError("no live instance");
        Handle root = g_ui->game_object_of(self);
        const MethodInfo *get_components = method(go_class, "GetComponents", 1, {"System.Type"});
        auto f2 = [](float v) {
            char b[32];
            std::snprintf(b, sizeof(b), "%.1f", v);
            return std::string(b);
        };
        std::function<void(Handle, const std::string &)> walk = [&](Handle go, const std::string &path) {
            std::string line = "debug: tree " + path + (g_ui->active_self(go) ? "" : " (inactive)");
            Object *array = invoke(get_components, reinterpret_cast<Object *>(go), {engine::type_object(component)});
            if (array) {
                auto *raw = reinterpret_cast<uint8_t *>(array);
                size_t count = *reinterpret_cast<uintptr_t *>(raw + 3 * sizeof(void *));
                Object **items = reinterpret_cast<Object **>(raw + 4 * sizeof(void *));
                line += " [";
                for (size_t i = 0; i < count; ++i) line += (i ? ", " : "") + (items[i] ? engine::class_name(items[i]) : "?");
                line += "]";
            }
            RectData r = g_ui->rect(go);
            Vec2 size = g_ui->rect_size(go);
            line += " anchors (" + f2(r.anchorMin.x) + "," + f2(r.anchorMin.y) + ")-(" + f2(r.anchorMax.x) + "," +
                    f2(r.anchorMax.y) + ") pos (" + f2(r.anchoredPosition.x) + "," + f2(r.anchoredPosition.y) +
                    ") delta (" + f2(r.sizeDelta.x) + "," + f2(r.sizeDelta.y) + ") pivot (" + f2(r.pivot.x) + "," +
                    f2(r.pivot.y) + ") size " + f2(size.x) + "x" + f2(size.y);
            auto prop = [&](Comp c, Prop p) {
                try {
                    return f2(static_cast<float>(g_ui->get(go, c, p)));
                } catch (const std::exception &) {
                    return std::string("?");
                }
            };
            if (g_ui->has(go, Comp::Tmp))
                line += " tmp size " + prop(Comp::Tmp, Prop::TmpFontSize) + " auto " + prop(Comp::Tmp, Prop::TmpAutoSize) +
                        " min " + prop(Comp::Tmp, Prop::TmpFontSizeMin) + " max " + prop(Comp::Tmp, Prop::TmpFontSizeMax) +
                        " overflow " + prop(Comp::Tmp, Prop::TmpOverflowMode);
            if (g_ui->has(go, Comp::Stm)) line += " stm size " + prop(Comp::Stm, Prop::StmSize);
            for (Comp c : {Comp::VLayout, Comp::HLayout})
                if (g_ui->has(go, c))
                    line += std::string(" ") + comp_name(c) + " spacing " + prop(c, Prop::LgSpacing) + " ctrlH " +
                            prop(c, Prop::LgControlHeight) + " expandH " + prop(c, Prop::LgExpandHeight);
            if (g_ui->has(go, Comp::SizeFitter))
                line += " fitter h " + prop(Comp::SizeFitter, Prop::FitHorizontal) + " v " +
                        prop(Comp::SizeFitter, Prop::FitVertical);
            if (g_ui->has(go, Comp::LayoutElement))
                line += " element ignore " + prop(Comp::LayoutElement, Prop::LeIgnoreLayout) + " prefH " +
                        prop(Comp::LayoutElement, Prop::LePreferredHeight) + " minH " +
                        prop(Comp::LayoutElement, Prop::LeMinHeight);
            g_log.write(Level::Info, line);
            for (int i = 0, n = g_ui->child_count(go); i < n; ++i) {
                Handle c = g_ui->child(go, i);
                walk(c, path + "/" + g_ui->name(c));
            }
        };
        try {
            walk(root, g_ui->name(root));
        } catch (...) {
            g_ui->end_call();
            throw;
        }
        g_ui->end_call();
        return;
    }
    if (parts.size() == 1 && parts[0] == "background") {
        // Keep the game running while unfocused, for unattended checks.
        auto set = reinterpret_cast<void (*)(bool)>(
            il2cpp::il2cpp_resolve_icall("UnityEngine.Application::set_runInBackground(System.Boolean)"));
        if (!set) throw EngineError("runInBackground icall unavailable");
        set(true);
        g_log.write(Level::Info, "debug: running in background");
        return;
    }
    if (parts.size() >= 4 && parts[0] == "callf") {
        // callf|Namespace.Class|field|Method|args...: calls a method on a field's object.
        size_t dot = parts[1].rfind('.');
        Class *k = engine::find_class(parts[1].substr(0, dot).c_str(), parts[1].substr(dot + 1).c_str());
        if (!k) throw EngineError("class not found");
        Class *object = engine::find_class("UnityEngine", "Object");
        Object *owner = invoke(method(object, "FindFirstObjectByType", 1, {"System.Type"}), nullptr, {engine::type_object(k)});
        if (!owner) throw EngineError("no live instance");
        il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(k, parts[2].c_str());
        if (!f) throw EngineError("field not found");
        Object *target = nullptr;
        il2cpp::il2cpp_field_get_value(owner, f, &target);
        if (!target) throw EngineError("field is null");
        size_t given = parts.size() - 4;
        const MethodInfo *m = engine::find_method(il2cpp::il2cpp_object_get_class(target), parts[3].c_str(), static_cast<int>(given));
        if (!m) throw EngineError("method not found");
        void *args[8] = {};
        float floats[8] = {};
        bool bools[8] = {};
        int32_t ints[8] = {};
        for (size_t i = 0; i < given && i < 8; ++i) {
            char *t = il2cpp::il2cpp_type_get_name(il2cpp::il2cpp_method_get_param(m, static_cast<uint32_t>(i)));
            std::string type = t ? t : "";
            if (t) il2cpp::il2cpp_free(t);
            const std::string &v = parts[i + 4];
            if (type == "System.Single") { floats[i] = static_cast<float>(std::atof(v.c_str())); args[i] = &floats[i]; }
            else if (type == "System.Boolean") { bools[i] = v == "true"; args[i] = &bools[i]; }
            else if (type == "System.Int32") { ints[i] = std::atoi(v.c_str()); args[i] = &ints[i]; }
            else args[i] = engine::to_string(v);
        }
        il2cpp::Exception *exc = nullptr;
        il2cpp::il2cpp_runtime_invoke(m, target, args, &exc);
        g_log.write(Level::Info, "debug: " + parts[2] + "." + parts[3] + (exc ? " threw" : " called"));
        return;
    }
    if (parts.size() == 3 && parts[0] == "getstatic") {
        // getstatic|Namespace.Class|field: logs a static string field.
        size_t dot = parts[1].rfind('.');
        Class *k = engine::find_class(parts[1].substr(0, dot).c_str(), parts[1].substr(dot + 1).c_str());
        if (!k) throw EngineError("class not found");
        il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(k, parts[2].c_str());
        if (!f) throw EngineError("field not found");
        String *value = nullptr;
        il2cpp::il2cpp_field_static_get_value(f, &value);
        g_log.write(Level::Info, "debug: " + parts[1] + "." + parts[2] + " = \"" + engine::to_utf8(value) + "\"");
        return;
    }
    if (parts.size() == 3 && parts[0] == "get") {
        // get|Namespace.Class|field.field...: logs a value on the first live instance.
        size_t dot = parts[1].rfind('.');
        std::string ns = dot == std::string::npos ? "" : parts[1].substr(0, dot);
        std::string cls = dot == std::string::npos ? parts[1] : parts[1].substr(dot + 1);
        Class *k = engine::find_class(ns.c_str(), cls.c_str());
        if (!k) throw EngineError("class not found");
        Class *object = engine::find_class("UnityEngine", "Object");
        Object *cur = invoke(method(object, "FindFirstObjectByType", 1, {"System.Type"}), nullptr, {engine::type_object(k)});
        std::istringstream path(parts[2]);
        std::string out;
        for (std::string name; std::getline(path, name, '.');) {
            if (!cur) throw EngineError("null before " + name);
            il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(il2cpp::il2cpp_object_get_class(cur), name.c_str());
            if (!f) throw EngineError("field " + name + " not found");
            char *t = il2cpp::il2cpp_type_get_name(il2cpp::il2cpp_field_get_type(f));
            std::string type = t ? t : "";
            if (t) il2cpp::il2cpp_free(t);
            uint8_t buf[16] = {};
            il2cpp::il2cpp_field_get_value(cur, f, buf);
            if (type == "System.Boolean") out = buf[0] ? "true" : "false";
            else if (type == "System.Single") out = std::to_string(*reinterpret_cast<float *>(buf));
            else if (type == "System.Int32") out = std::to_string(*reinterpret_cast<int32_t *>(buf));
            else if (type == "System.String") out = "\"" + engine::to_utf8(*reinterpret_cast<String **>(buf)) + "\"";
            else { cur = *reinterpret_cast<Object **>(buf); out = type; continue; }
            cur = nullptr;
        }
        g_log.write(Level::Info, "debug: " + parts[1] + "." + parts[2] + " = " + out);
        return;
    }
    if (parts.size() == 2 && parts[0] == "press") {
        // press|Label: clicks the active Button whose text is Label.
        Class *object = engine::find_class("UnityEngine", "Object");
        Class *component = engine::find_class("UnityEngine", "Component");
        Class *btn = engine::find_class("UnityEngine.UI", "Button");
        Class *tmp = engine::find_class("TMPro", "TMP_Text");
        Class *behaviour = engine::find_class("UnityEngine", "Behaviour");
        int32_t sort = 0;
        Object *array = invoke(method(object, "FindObjectsByType", 2, {"System.Type", "UnityEngine.FindObjectsSortMode"}),
                               nullptr, {engine::type_object(btn), &sort});
        if (!array) throw EngineError("no buttons");
        // Il2CppArray: header (klass, monitor, bounds, max_length), then elements.
        auto *raw = reinterpret_cast<uint8_t *>(array);
        size_t count = *reinterpret_cast<uintptr_t *>(raw + 3 * sizeof(void *));
        Object **items = reinterpret_cast<Object **>(raw + 4 * sizeof(void *));
        for (size_t i = 0; i < count; ++i) {
            Object *b = items[i];
            if (!engine::unbox<bool>(invoke(method(behaviour, "get_isActiveAndEnabled", 0), b))) continue;
            bool inactive = false;
            Object *label = invoke(method(component, "GetComponentInChildren", 2, {"System.Type", "System.Boolean"}), b,
                                   {engine::type_object(tmp), &inactive});
            if (!label) continue;
            std::string text = engine::to_utf8(reinterpret_cast<String *>(invoke(method(tmp, "get_text", 0), label)));
            if (text != parts[1]) continue;
            Object *event = invoke(method(btn, "get_onClick", 0), b);
            invoke(method(il2cpp::il2cpp_object_get_class(event), "Invoke", 0), event);
            g_log.write(Level::Info, "debug: pressed '" + parts[1] + "'");
            return;
        }
        throw EngineError("no active button labelled '" + parts[1] + "'");
    }
    if (parts.size() == 3 && parts[0] == "click") {
        // click|Namespace.Class|buttonField: invokes that Button's onClick.
        size_t dot = parts[1].rfind('.');
        std::string ns = dot == std::string::npos ? "" : parts[1].substr(0, dot);
        std::string cls = dot == std::string::npos ? parts[1] : parts[1].substr(dot + 1);
        Class *k = engine::find_class(ns.c_str(), cls.c_str());
        if (!k) throw EngineError("class not found");
        Class *object = engine::find_class("UnityEngine", "Object");
        Object *self = invoke(method(object, "FindFirstObjectByType", 1, {"System.Type"}), nullptr, {engine::type_object(k)});
        if (!self) throw EngineError("no live instance");
        il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(k, parts[2].c_str());
        if (!f) throw EngineError("field not found");
        Object *button = nullptr;
        il2cpp::il2cpp_field_get_value(self, f, &button);
        if (!button) throw EngineError("field is null");
        if (engine::class_name(button) == "UnityEngine.GameObject") {
            Class *go = engine::find_class("UnityEngine", "GameObject");
            Class *btn = engine::find_class("UnityEngine.UI", "Button");
            button = invoke(method(go, "GetComponent", 1, {"System.Type"}), button, {engine::type_object(btn)});
            if (!button) throw EngineError("object has no Button");
        }
        Object *event = invoke(method(il2cpp::il2cpp_object_get_class(button), "get_onClick", 0), button);
        invoke(method(il2cpp::il2cpp_object_get_class(event), "Invoke", 0), event);
        g_log.write(Level::Info, "debug: clicked " + parts[1] + "." + parts[2]);
        return;
    }
    if (parts.size() < 2 || parts[0] != "call") {
        g_log.write(Level::Info, "debug: ignored '" + line + "'");
        return;
    }
    const std::string &target = parts[1];
    size_t m_dot = target.rfind('.');
    if (m_dot == std::string::npos || m_dot == 0) throw EngineError("expected Namespace.Class.Method");
    size_t c_dot = target.rfind('.', m_dot - 1);
    size_t cls_start = c_dot == std::string::npos ? 0 : c_dot + 1;
    std::string ns = c_dot == std::string::npos ? "" : target.substr(0, c_dot);
    std::string cls = target.substr(cls_start, m_dot - cls_start);
    std::string name = target.substr(m_dot + 1);
    Class *k = engine::find_class(ns.c_str(), cls.c_str());
    if (!k) throw EngineError("class " + ns + "." + cls + " not found");
    size_t given = parts.size() - 2;
    const MethodInfo *m = nullptr;
    for (int argc = static_cast<int>(given); argc <= static_cast<int>(given) + 3 && !m; ++argc)
        m = engine::find_method(k, name.c_str(), argc);
    if (!m) throw EngineError("method " + name + " not found");
    uint32_t iflags = 0;
    bool is_static = (il2cpp::il2cpp_method_get_flags(m, &iflags) & 0x10) != 0;
    Object *self = nullptr;
    if (!is_static) {
        il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(k, "instance");
        if (f) il2cpp::il2cpp_field_static_get_value(f, &self);
        if (!self) {
            // No singleton: use the first live object of the class.
            Class *object = engine::find_class("UnityEngine", "Object");
            const MethodInfo *find = engine::find_method(object, "FindFirstObjectByType", 1, {"System.Type"});
            if (!find) find = engine::find_method(object, "FindObjectOfType", 1, {"System.Type"});
            if (!find) throw EngineError("no instance and no FindObjectOfType");
            self = invoke(find, nullptr, {engine::type_object(k)});
        }
        if (!self) throw EngineError("no live instance");
    }
    void *args[8] = {};
    int32_t ints[8] = {};
    bool bools[8] = {};
    for (size_t i = 0; i < given && i < 8; ++i) {
        char *t = il2cpp::il2cpp_type_get_name(il2cpp::il2cpp_method_get_param(m, static_cast<uint32_t>(i)));
        std::string type = t ? t : "";
        if (t) il2cpp::il2cpp_free(t);
        if (type == "System.Int32") {
            ints[i] = std::atoi(parts[i + 2].c_str());
            args[i] = &ints[i];
        } else if (type == "System.Boolean") {
            bools[i] = parts[i + 2] == "true";
            args[i] = &bools[i];
        } else {
            args[i] = engine::to_string(parts[i + 2]);
        }
    }
    il2cpp::Exception *exc = nullptr;
    il2cpp::il2cpp_runtime_invoke(m, self, args, &exc);
    g_log.write(Level::Info, "debug: " + target + (exc ? " threw " + engine::class_name(reinterpret_cast<Object *>(exc)) : " called"));
}

void poll_commands() {
    if (GetFileAttributesW(g_command_file.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    std::string text;
    read_file(g_command_file, text);
    DeleteFileW(g_command_file.c_str());
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty()) continue;
        try {
            run_command(line);
        } catch (const std::exception &e) {
            g_log.write(Level::Info, "debug: '" + line + "' failed: " + e.what());
        }
    }
}

// --- focus (FR-UI-36/37) -------------------------------------------------------------

using set_bool_icall = void (*)(bool);
set_bool_icall g_set_run_in_background = nullptr;
const MethodInfo *g_get_run_in_background = nullptr;
bool g_focus_reapplied_logged = false;

void enforce_pause_when_unfocused() {
    if (!g_runtime->global_enabled("pause_when_unfocused")) return;
    try {
        if (!g_set_run_in_background) {
            // The managed setter is stripped from this build; the engine's
            // internal call is always registered.
            g_set_run_in_background = reinterpret_cast<set_bool_icall>(
                il2cpp::il2cpp_resolve_icall("UnityEngine.Application::set_runInBackground(System.Boolean)"));
            if (!g_set_run_in_background) {
                g_set_run_in_background = reinterpret_cast<set_bool_icall>(
                    il2cpp::il2cpp_resolve_icall("UnityEngine.Application::set_runInBackground"));
            }
            Class *app = engine::find_class("UnityEngine", "Application");
            g_get_run_in_background = app ? engine::find_method(app, "get_runInBackground", 0) : nullptr;
            if (!g_set_run_in_background || !g_get_run_in_background) {
                g_runtime->global_failed("pause_when_unfocused", "Application.runInBackground is unavailable");
                return;
            }
        }
        bool running = engine::unbox<bool>(invoke(g_get_run_in_background, nullptr));
        if (!running) {
            g_runtime->global_applied("pause_when_unfocused");
            return;
        }
        g_set_run_in_background(false);
        if (engine::unbox<bool>(invoke(g_get_run_in_background, nullptr))) {
            g_runtime->global_failed("pause_when_unfocused", "the engine ignored runInBackground = false");
            return;
        }
        if (g_runtime->statuses().back().state == UnitState::Applied && !g_focus_reapplied_logged) {
            g_focus_reapplied_logged = true;
            g_log.write(Level::Info, "the game turned run-in-background on again; turned it off");
        }
        g_runtime->global_applied("pause_when_unfocused");
    } catch (const std::exception &e) {
        g_runtime->global_failed("pause_when_unfocused", e.what());
    }
}

void log_versions() {
    try {
        Class *app = engine::find_class("UnityEngine", "Application");
        std::string game = engine::to_utf8(reinterpret_cast<String *>(invoke(method(app, "get_version", 0), nullptr)));
        std::string unity =
            engine::to_utf8(reinterpret_cast<String *>(invoke(method(app, "get_unityVersion", 0), nullptr)));
        g_log.write(Level::Info, "game version " + game + ", Unity " + unity);
    } catch (const std::exception &e) {
        g_log.write(Level::Warn, std::string("could not read the game version: ") + e.what());
    }
}

void evidence_frame();
void investigation_frame();
void deduction_frame();
void psych_frame();
void right_stick_frame();
void save_return_frame();
void flashback_frame();
void gui_toggle_frame();

void on_frame(Object *) {
    ++g_frames;
    if (g_frames == 1) {
        log_versions();
        enforce_pause_when_unfocused();
    } else if (g_frames % 300 == 0) {
        enforce_pause_when_unfocused();  // cheap; catches the game turning it back on
    }
    if (g_runtime->wants_frames()) g_runtime->on_frame(*g_ui);
    evidence_frame();
    investigation_frame();
    deduction_frame();
    psych_frame();
    right_stick_frame();
    save_return_frame();
    flashback_frame();
    gui_toggle_frame();
    if (g_commands && g_frames % 30 == 0) poll_commands();
}

struct HookSpec {
    Target target;
    const char *ns, *cls, *name;
    int argc;
    Shape shape;
    bool prefix;
};

// Each target is announced by its controller's Awake (runs when the prefab
// is instantiated, before the first frame shows it) and by later entry points
// as a fallback.
const HookSpec kHooks[] = {
    {Target::DialogueBox, "VisualNovel", "DialogueBox", "Awake", 0, Shape::Instance0, false},
    {Target::TextLog, "VisualNovel", "TextLogGUI", "Awake", 0, Shape::Instance0, false},
    {Target::ItemMenu, "Courtroom", "ItemMenu", "Awake", 0, Shape::Instance0, false},
    {Target::Notification, "UIBase", "AnimatedGUIObject", "Awake", 0, Shape::Instance0, false},
    {Target::Notification, "Courtroom", "AddItemDisplay", "YarnAddItem", 2, Shape::InstanceRetStr2, true},
    {Target::Notification, "Courtroom", "AddItemDisplay", "YarnUpdateItem", 3, Shape::InstanceRetStr3, true},
    {Target::ImageDisplay, "VisualNovel", "ImageDisplay", "SetImage", 1, Shape::InstanceStr1, true},
    {Target::ImageDisplay, "UIBase", "GUIObject", "Show", 0, Shape::InstanceRet0, true},
    // Before Awake: Awake reopens the tab shown last (SettingsMenu.lastTab), which
    // may be the mod's tab, so it must already be registered.
    {Target::SettingsMenu, "UIBase", "SettingsMenu", "Awake", 0, Shape::Instance0, true},
    // Not Awake: its body is shared with many other classes' Awake (identical
    // code folding), so a hook there runs for unrelated objects at start-up.
    // LoadMenu fills the slots each time the menu opens.
    {Target::SaveMenu, "VisualNovel", "SaveMenu", "LoadMenu", 1, Shape::InstanceStr1, false},
    // The class has no Awake; Start runs before its first frame is drawn, and
    // SetText (before the text is assigned) covers a Start the hook misses.
    {Target::PsychProfile, "Courtroom", "PsychProfileGUI", "Start", 0, Shape::Instance0, false},
    {Target::PsychProfile, "Courtroom", "PsychProfileGUI", "SetText", 1, Shape::InstanceStr1, true},
};

// SettingsMenu.lastTab is static: the tab shown last in this session, reopened
// by the next menu's Awake. If that tab is not in this menu (the mod's tab when
// it could not be added), the game's Awake fails and the menu stays broken, so
// fall back to the first tab. Runs before Awake, after the tab was added.
void forget_missing_last_tab(Object *self) {
    if (!self || engine::class_name(self) != "UIBase.SettingsMenu") return;
    il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(il2cpp::il2cpp_object_get_class(self), "lastTab");
    if (!f) return;
    String *last = nullptr;
    il2cpp::il2cpp_field_static_get_value(f, &last);
    if (!last) return;
    std::string name = engine::to_utf8(last);
    if (name.empty()) return;  // nothing shown yet this session
    Handle go = g_ui->game_object_of(self);
    std::vector<std::string> tabs = g_ui->settings_tabs(go);
    if (tabs.empty() || std::find(tabs.begin(), tabs.end(), name) != tabs.end()) return;
    il2cpp::il2cpp_field_static_set_value(f, engine::to_string(tabs.front()));
    g_log.write(Level::Info, "settings menu: last tab '" + name + "' is not available; opening '" + tabs.front() + "'");
}

// The game's dropdown script stays on the mod's settings (it opens the list and
// handles navigation), but must not load or store their values in the game's
// own settings: these methods are skipped for objects named "LTM ...".
struct SkipSpec {
    const char *name;
    int argc;
    Shape shape;
};
const SkipSpec kSkips[] = {
    {"Start", 0, Shape::Instance0},
    {"ResetSelectedOption", 0, Shape::Instance0},
    {"OnDropdownOption", 1, Shape::InstanceInt1},
};

bool is_mod_object(Object *component) {
    Handle go = g_ui->game_object_of(component);
    return go && g_ui->name(go).rfind("LTM ", 0) == 0;
}

// Installs the skips; false (with the reason) when any is missing.
bool install_skips(std::string &reason) {
    Class *k = engine::find_class("UIBase", "CustomSettingDropdown");
    if (!k) {
        reason = "CustomSettingDropdown not found";
        return false;
    }
    for (const SkipSpec &spec : kSkips) {
        const MethodInfo *m = nullptr;
        // Only the class's own method: a base-class body is shared with other dropdowns.
        void *it = nullptr;
        while (const MethodInfo *c = il2cpp::il2cpp_class_get_methods(k, &it)) {
            if (std::string(il2cpp::il2cpp_method_get_name(c)) == spec.name &&
                static_cast<int>(il2cpp::il2cpp_method_get_param_count(c)) == spec.argc)
                m = c;
        }
        std::string where = std::string("CustomSettingDropdown.") + spec.name;
        if (!m) {
            reason = where + " not found";
            return false;
        }
        std::string error;
        if (!hook(m, spec.shape, true, nullptr, error, is_mod_object)) {
            reason = where + ": " + error;
            return false;
        }
    }
    return true;
}

// --- directional navigation (FR-UI-51) -----------------------------------------------
// Unity's automatic navigation (Selectable.FindSelectable) considers every
// selectable in the scene; with wrap-around it takes the one farthest away in
// the opposite direction, wherever it is. From an open menu that can be a
// button behind it, off screen or hidden, so the highlight disappears. This
// happens in the unmodded game too. Unity's pick is kept when it is in the same menu
// and visible; otherwise the same search runs over those only, and with none
// the selection stays.

const char *const kNavigation = "gamepad_navigation";

std::string nav_name(Object *selectable) {
    Handle go = selectable ? g_ui->game_object_of(selectable) : nullptr;
    return go ? "'" + g_ui->name(go) + "'" : "nothing";
}

Object *navigate(Object *self, Object *result, nav::Dir dir) {
    if (!self || !g_runtime->global_enabled(kNavigation)) return result;
    try {
        if ((dir == nav::Dir::Up || dir == nav::Dir::Down) && g_ui->inside(self, Comp::SaveMenu)) {
            // The Save/Load slots: the next slot up or down, wrapping as in the
            // game, but empty slots included (the game makes them unreachable
            // in the Load menu). They stay unclickable where the game says so.
            if (Object *slot = g_ui->save_slot_neighbour(self, dir == nav::Dir::Down)) return slot;
            return result;
        }
        // The evidence items: a grid that wraps within each row and column.
        if (g_ui->inside(self, Comp::ItemMenu)) {
            if (Object *item = g_ui->grid_neighbour(self, dir)) return item;
        }
        if (!result) return result;
        Handle canvas = g_ui->root_canvas(self);
        if (!canvas) return result;
        nav::Item me;
        try {
            me = g_ui->nav_item(self, canvas);
        } catch (const Mismatch &) {
            return result;  // not a UI object: Unity's choice
        }
        if (!nav::corrects(me)) return result;
        Bounds screen = g_ui->bounds_in(canvas, canvas);
        try {
            if (nav::valid(me, g_ui->nav_item(result, canvas), screen)) return result;
        } catch (const Mismatch &) {
        }
        std::vector<nav::Item> items;
        std::vector<Object *> objects;
        for (Object *o : g_ui->all_selectables()) {
            try {
                items.push_back(g_ui->nav_item(o, canvas));
                objects.push_back(o);
            } catch (const Mismatch &) {
            }
        }
        int i = nav::pick(me, dir, items, screen);
        Object *chosen = i >= 0 ? objects[static_cast<size_t>(i)] : nullptr;
        static const char *const names[] = {"left", "right", "up", "down"};
        g_log.write(Level::Debug, "navigation: " + std::string(names[static_cast<int>(dir)]) + " from " + nav_name(self) +
                                      ": " + nav_name(result) + " is outside the menu or the view, " +
                                      (chosen ? "selecting " + nav_name(chosen) : std::string("staying")));
        return chosen;
    } catch (const std::exception &e) {
        g_runtime->global_failed(kNavigation, e.what());
        return result;
    }
}

void install_investigation();
void install_deduction();

// Hooks Selectable.FindSelectableOn{Left,Right,Up,Down}, which Selectable.OnMove
// calls; Scrollbar and Slider override them and call these.
void install_navigation() {
    if (!g_runtime->global_enabled(kNavigation)) return;
    Class *k = engine::find_class("UnityEngine.UI", "Selectable");
    if (!k) {
        g_runtime->global_failed(kNavigation, "Selectable not found");
        return;
    }
    struct Spec {
        const char *name;
        nav::Dir dir;
    };
    const Spec specs[] = {{"FindSelectableOnLeft", nav::Dir::Left},
                          {"FindSelectableOnRight", nav::Dir::Right},
                          {"FindSelectableOnUp", nav::Dir::Up},
                          {"FindSelectableOnDown", nav::Dir::Down}};
    // Each direction needs its own body, or the filter can't tell them apart.
    std::vector<void *> bodies;
    for (const Spec &spec : specs) {
        const MethodInfo *m = engine::find_method(k, spec.name, 0);
        std::string where = std::string("Selectable.") + spec.name;
        if (!m || !returns_as_shaped(m, Shape::InstanceRetFilter0)) {
            g_runtime->global_failed(kNavigation, where + (m ? " has an unexpected return type" : " not found"));
            return;
        }
        void *body = engine::method_pointer(m);
        if (std::find(bodies.begin(), bodies.end(), body) != bodies.end()) {
            g_runtime->global_failed(kNavigation, where + " shares its code with another direction");
            return;
        }
        bodies.push_back(body);
    }
    // Engine methods stripped from the game build fail here, not on the first press.
    std::string missing = g_ui->nav_missing();
    if (!missing.empty()) {
        g_runtime->global_failed(kNavigation, missing + " is unavailable");
        return;
    }
    for (const Spec &spec : specs) {
        std::string error;
        nav::Dir dir = spec.dir;
        Filter filter = [dir](Object *self, Object *result) { return navigate(self, result, dir); };
        if (!hook(engine::find_method(k, spec.name, 0), Shape::InstanceRetFilter0, false, nullptr, error, nullptr, filter)) {
            // Directions hooked so far stay harmless: the filter checks the state.
            g_runtime->global_failed(kNavigation, std::string("Selectable.") + spec.name + ": " + error);
            return;
        }
    }
    g_runtime->global_applied(kNavigation);
    install_deduction();
}


// --- evidence menu buttons (FR-UI-53) ---------------------------------------------
// With a controller, the evidence menu presents with Y instead of RB, and LB/RB
// switch between its tabs (Clues, Spells, People). The game reads Present with
// Rewired's Player.GetButtonDown("Present") (ItemMenu.ITEM_SUBMIT); while the
// menu is open in controller mode, that query answers for the button
// of "Text Log" (Y), so RB no longer presents. LB and RB are the buttons of
// "Press" and "Present"; the tick reads them unfiltered and selects the
// neighbouring tab, which loads its list (EvidenceTabButton.OnSelect). The
// Present button's glyph (an InputGlyph) shows "Text Log"'s button. The game
// reads none of these actions otherwise while the menu is open. Keyboard and
// mouse are unchanged.

const char *const kEvidenceButtons = "evidence_buttons";

struct EvidenceButtons {
    const MethodInfo *button_down = nullptr;  // Rewired.Player.GetButtonDown(string)
    BoolOriginal original = nullptr;
    String *present = nullptr, *text_log = nullptr, *press = nullptr;  // pinned
    Class *item_menu = nullptr, *player = nullptr, *mode = nullptr, *input_glyph = nullptr, *event_system = nullptr,
          *tab_button = nullptr;
    il2cpp::FieldInfo *input = nullptr, *mode_instance = nullptr, *mode_active = nullptr, *current_tab = nullptr,
                      *tab_buttons = nullptr, *tab_object = nullptr, *glyph_action = nullptr, *glyph_input = nullptr;
    Handle menu = nullptr;        // the newest evidence menu (retained)
    Handle glyph_menu = nullptr;  // the menu whose glyph was switched
    bool open = false;            // open and focused this frame
};
EvidenceButtons g_ev;

bool equals(String *s, const char *ascii) {
    if (!s) return false;
    int32_t n = il2cpp::il2cpp_string_length(s);
    const char16_t *c = il2cpp::il2cpp_string_chars(s);
    for (int32_t i = 0; i < n; ++i)
        if (!ascii[i] || c[i] != static_cast<char16_t>(static_cast<unsigned char>(ascii[i]))) return false;
    return ascii[n] == '\0';
}

Object *field_object(Object *o, il2cpp::FieldInfo *f) {
    Object *v = nullptr;
    il2cpp::il2cpp_field_get_value(o, f, &v);
    return v;
}

bool is_static(il2cpp::FieldInfo *f) { return (il2cpp::il2cpp_field_get_flags(f) & 0x10) != 0; }

// Whether the game is in controller mode (UIBase.ControllerModeHandler, which
// also switches the buttons between text and controller glyphs). Reads fields
// only, so the input filter can call it.
bool controller_mode(il2cpp::FieldInfo *instance, il2cpp::FieldInfo *active_field) {
    bool active = false;
    if (is_static(active_field)) {
        il2cpp::il2cpp_field_static_get_value(active_field, &active);
        return active;
    }
    Object *handler = nullptr;
    il2cpp::il2cpp_field_static_get_value(instance, &handler);
    if (!handler) return false;
    il2cpp::il2cpp_field_get_value(handler, active_field, &active);
    return active;
}

bool controller_mode() { return controller_mode(g_ev.mode_instance, g_ev.mode_active); }

bool is_below(Handle go, Handle root) {
    for (Handle h = go; h; h = g_ui->parent(h))
        if (h == root) return true;
    return false;
}

// The InputGlyph of the Present button shows the button that now presents.
void switch_present_glyph(Handle menu) {
    Handle icon = g_ui->find(menu, "Present Button/Controller/Icon");
    if (!icon) throw Mismatch("evidence menu has no Present button glyph");
    Object *glyph = invoke(method(g_classes->GameObject, "GetComponent", 1, {"System.Type"}), icon,
                           {engine::type_object(g_ev.input_glyph)});
    if (!glyph) throw Mismatch("Present button glyph is no InputGlyph");
    String *action = nullptr;
    il2cpp::il2cpp_field_get_value(glyph, g_ev.glyph_action, &action);
    if (!equals(action, "Present")) throw Mismatch("Present button glyph shows '" + engine::to_utf8(action) + "'");
    il2cpp::il2cpp_field_set_value(glyph, g_ev.glyph_action, g_ev.text_log);
    // An inactive button's glyph isn't set up yet (no player); its Start draws
    // the new action. One already set up is redrawn now.
    if (field_object(glyph, g_ev.glyph_input)) invoke(method(g_ev.input_glyph, "UpdateGlyph", 0), glyph);
}

// Selects the tab `step` places from the current one, wrapping around. With an
// item selected, the first item of the new tab is selected afterwards.
void switch_tab(Handle menu, Object *item_menu, Handle selected, int step) {
    Handle tabs = g_ui->find(menu, "Tabs");
    if (!tabs) throw Mismatch("evidence menu has no Tabs");
    std::vector<Handle> list;
    for (int i = 0; i < g_ui->child_count(tabs); ++i) {
        Handle t = g_ui->child(tabs, i);
        if (g_ui->active_self(t) && g_ui->has(t, Comp::Button)) list.push_back(t);
    }
    if (list.size() < 2) return;
    // ItemMenu.tabButtons[currentTab].gameObj is the open tab.
    int32_t index = 0;
    il2cpp::il2cpp_field_get_value(item_menu, g_ev.current_tab, &index);
    Object *array = field_object(item_menu, g_ev.tab_buttons);
    if (!array) throw Mismatch("evidence menu has no tab list");
    auto *raw = reinterpret_cast<uint8_t *>(array);
    size_t count = *reinterpret_cast<uintptr_t *>(raw + 3 * sizeof(void *));
    if (index < 0 || static_cast<size_t>(index) >= count) throw Mismatch("evidence menu's current tab is out of range");
    Object *entry = reinterpret_cast<Object **>(raw + 4 * sizeof(void *))[index];
    Handle current = entry ? field_object(entry, g_ev.tab_object) : nullptr;
    auto at = std::find(list.begin(), list.end(), current);
    if (at == list.end()) throw Mismatch("evidence menu's current tab is not shown");
    int n = static_cast<int>(list.size());
    int next = nav::step_wrapping(static_cast<int>(at - list.begin()), n, step > 0);
    if (next < 0) return;
    Handle target = list[static_cast<size_t>(next)];
    bool on_item = g_ui->parent(selected) != tabs;
    Object *system = invoke(method(g_ev.event_system, "get_current", 0), nullptr);
    if (!system) return;
    const MethodInfo *select = method(g_ev.event_system, "SetSelectedGameObject", 1, {"UnityEngine.GameObject"});
    invoke(select, system, {target});
    g_log.write(Level::Debug, "evidence buttons: tab " + g_ui->name(target));
    if (!on_item) return;
    Handle grid = g_ui->find(menu, "Container/Left/Scroll View/Viewport/Content");
    for (int i = 0; grid && i < g_ui->child_count(grid); ++i) {
        Handle item = g_ui->child(grid, i);
        if (g_ui->active_self(item) && g_ui->has(item, Comp::Button)) {
            invoke(select, system, {item});
            return;
        }
    }
}

void evidence_frame() {
    g_ev.open = false;
    if (!g_ev.menu || !g_runtime->global_enabled(kEvidenceButtons)) return;
    try {
        Handle menu = g_ev.menu;
        if (!g_ui->alive(menu)) {
            g_ui->release(menu);
            g_ev.menu = g_ev.glyph_menu = nullptr;
            return;
        }
        if (g_ev.glyph_menu != menu) {
            g_ev.glyph_menu = menu;
            switch_present_glyph(menu);
        }
        if (!g_ui->active_in_hierarchy(menu)) return;
        // Only while the menu has the focus (no popup or other menu on top).
        Handle selected = g_ui->selected();
        if (!selected || !is_below(selected, menu)) return;
        g_ev.open = true;
        Object *item_menu = invoke(method(g_classes->GameObject, "GetComponent", 1, {"System.Type"}), menu,
                                   {engine::type_object(g_ev.item_menu)});
        Object *player = item_menu ? field_object(item_menu, g_ev.input) : nullptr;
        if (!player || !controller_mode()) return;
        // Not while a picture is viewed full screen.
        Handle viewer = g_ui->find(menu, "Image Display");
        if (viewer && g_ui->active_self(viewer)) return;
        bool left = g_ev.original(player, g_ev.press, g_ev.button_down);
        bool right = g_ev.original(player, g_ev.present, g_ev.button_down);
        if (left != right) switch_tab(menu, item_menu, selected, left ? -1 : 1);
    } catch (const std::exception &e) {
        g_ev.open = false;
        g_runtime->global_failed(kEvidenceButtons, e.what());
    }
}

// The game's Present query, while the menu is open with a controller.
bool filter_button_down(Object *self, String *action, bool result, BoolOriginal original, const MethodInfo *mi) {
    if (!g_ev.open || !equals(action, "Present")) return result;
    return controller_mode() ? original(self, g_ev.text_log, mi) : result;
}

String *pinned_string(const char *s) {
    String *str = engine::to_string(s);
    il2cpp::il2cpp_gchandle_new(reinterpret_cast<Object *>(str), false);  // kept for the session
    return str;
}

void install_evidence_buttons() {
    if (!g_runtime->global_enabled(kEvidenceButtons)) return;
    auto fail = [](const std::string &reason) { g_runtime->global_failed(kEvidenceButtons, reason); };
    EvidenceButtons &e = g_ev;
    e.item_menu = engine::find_class("Courtroom", "ItemMenu");
    e.player = engine::find_class("Rewired", "Player");
    e.mode = engine::find_class("UIBase", "ControllerModeHandler");
    e.input_glyph = engine::find_class("UIBase", "InputGlyph");
    e.event_system = engine::find_class("UnityEngine.EventSystems", "EventSystem");
    e.tab_button = engine::find_class("Courtroom", "ItemTabButton");
    if (!e.item_menu || !e.player || !e.mode || !e.input_glyph || !e.event_system || !e.tab_button) {
        fail("a game or Rewired class is missing");
        return;
    }
    auto field = [](Class *k, const char *name) { return il2cpp::il2cpp_class_get_field_from_name(k, name); };
    e.input = field(e.item_menu, "input");
    e.current_tab = field(e.item_menu, "currentTab");
    e.tab_buttons = field(e.item_menu, "tabButtons");
    e.tab_object = field(e.tab_button, "gameObj");
    e.mode_instance = field(e.mode, "instance");
    e.mode_active = field(e.mode, "controllerActive");
    e.glyph_action = field(e.input_glyph, "actionName");
    e.glyph_input = field(e.input_glyph, "input");
    // controllerActive is read from the static `instance`, unless it is static itself.
    bool mode_ok = e.mode_active && (is_static(e.mode_active) || (e.mode_instance && is_static(e.mode_instance)));
    if (!e.input || !e.current_tab || !e.tab_buttons || !e.tab_object || !mode_ok || !e.glyph_action || !e.glyph_input) {
        fail("a field the feature reads is missing");
        return;
    }
    e.button_down = engine::find_method(e.player, "GetButtonDown", 1, {"System.String"});
    const MethodInfo *update_glyph = engine::find_method(e.input_glyph, "UpdateGlyph", 0);
    const MethodInfo *awake = engine::find_method(e.item_menu, "Awake", 0);
    if (!e.button_down || !update_glyph || !awake ||
        !engine::find_method(e.event_system, "SetSelectedGameObject", 1, {"UnityEngine.GameObject"})) {
        fail("a method the feature calls is missing");
        return;
    }
    if (!returns_as_shaped(e.button_down, Shape::InstanceStrRetBool)) {
        fail("Player.GetButtonDown has an unexpected return type");
        return;
    }
    e.present = pinned_string("Present");
    e.text_log = pinned_string("Text Log");
    e.press = pinned_string("Press");
    std::string error;
    // Remember the newest evidence menu.
    Handler track = [](Object *self) {
        if (!self || !engine::is_a(self, g_ev.item_menu)) return;
        Handle go = g_ui->game_object_of(self);
        if (!go || go == g_ev.menu) return;
        if (g_ev.menu) g_ui->release(g_ev.menu);
        g_ui->retain(go);
        g_ev.menu = go;
    };
    if (!hook(awake, Shape::Instance0, false, track, error)) {
        fail("ItemMenu.Awake: " + error);
        return;
    }
    if (!hook(e.button_down, Shape::InstanceStrRetBool, false, nullptr, error, nullptr, nullptr, filter_button_down)) {
        fail("Player.GetButtonDown: " + error);
        return;
    }
    void *target = engine::method_pointer(e.button_down);
    for (int i = 0; i < g_slot_count; ++i)
        if (g_slots[i].target == target) e.original = reinterpret_cast<BoolOriginal>(g_slots[i].original);
    if (!e.original) {
        fail("Player.GetButtonDown: no original");
        return;
    }
    g_runtime->global_applied(kEvidenceButtons);
}

// --- investigation shortcuts (FR-UI-51a) --------------------------------------------
// The investigation choice (Examine, Talk, Move, Present, Menus) is a
// Courtroom.OptionButtonList, the Talk topics ("Conversations") a
// VisualNovel.BasicDialogueChoice with a back button, the Move screen a
// VisualNovel.MoveLocationMenu with a cancel button. None of them reads Start
// or B. With a controller, Start ("Open Menus", as in dialogue) presses the
// list's "Menus" option, and B ("Cancel") presses the shown back or cancel
// button, as A on that button would (Button.OnSubmit). Keyboard and mouse are
// unchanged. Reported as investigation_shortcuts ([features] navigation).
//
// The same tick keeps the choice's option used last (FR-UI-51c, core/navigation
// OptionMemory): when the selection comes back to the choice, the option
// selected before it left (not Menus when Start opened it) is selected again with
// EventSystem.SetSelectedGameObject. Travelling (MoveLocationMenu.Travel) and
// loading or starting a game forget it, through the shared story detours.
// Reported as investigation_selection ([features] navigation).

enum class Screen { None, Options, Move, Choice };

struct Investigation {
    bool ready = false;
    Class *button = nullptr, *re_input = nullptr, *player_helper = nullptr, *player = nullptr, *time = nullptr;
    il2cpp::FieldInfo *option_buttons = nullptr, *option_name = nullptr, *option_object = nullptr,
                      *cancel_button = nullptr, *back_button = nullptr, *mode_instance = nullptr,
                      *mode_active = nullptr;
    String *player_name = nullptr, *open_menus = nullptr, *cancel = nullptr;  // pinned
    // The screen the selection is in, by instance id of the selection and of
    // the screen's object; 0 = none.
    int selected_id = 0, screen_id = 0;
    Screen screen = Screen::None;
    // The screen that had the focus in the previous Unity frame, and that frame.
    int previous_screen_id = 0, frame = -1;
    std::string logged_options;  // the option names last logged
    // FR-UI-51c: set when what the option memory uses is resolved.
    bool selection_ready = false;
    Class *event_system = nullptr;
    nav::OptionMemory memory;
    // Rewired, for Start and B (FR-UI-51a) and Cancel in the evidence menu
    // (FR-UI-51c); set when resolved.
    bool input_ready = false;
    bool return_ready = false;  // FR-UI-51c's evidence menu return: resolved
    // FR-UI-51c, the evidence menu closed with Cancel: the last selection
    // outside the evidence menu (held), whether the selection is in the menu
    // (found again when the selection changes) and was there last frame.
    il2cpp::GCHandle before_menu = 0;
    bool selected_in_menu = false, was_in_menu = false, return_due = false;
    nav::MenuReturn menu_return;
};
Investigation g_inv;

String *pinned_string(const char *s);

// The elements of a managed array or List<T>.
std::vector<Object *> elements(Object *collection) {
    std::vector<Object *> out;
    if (!collection) return out;
    Class *k = il2cpp::il2cpp_object_get_class(collection);
    std::string name = il2cpp::il2cpp_class_get_name(k);
    Object *array = collection;
    size_t size = 0;
    if (name.size() > 2 && name.compare(name.size() - 2, 2, "[]") == 0) {
        size = *reinterpret_cast<uintptr_t *>(reinterpret_cast<uint8_t *>(array) + 3 * sizeof(void *));
    } else if (name == "List`1") {
        il2cpp::FieldInfo *items = il2cpp::il2cpp_class_get_field_from_name(k, "_items");
        il2cpp::FieldInfo *count = il2cpp::il2cpp_class_get_field_from_name(k, "_size");
        if (!items || !count) throw Mismatch("a List without _items/_size");
        int32_t n = 0;
        il2cpp::il2cpp_field_get_value(collection, count, &n);
        array = field_object(collection, items);
        if (!array || n < 0) return out;
        size_t capacity = *reinterpret_cast<uintptr_t *>(reinterpret_cast<uint8_t *>(array) + 3 * sizeof(void *));
        size = std::min(static_cast<size_t>(n), capacity);
    } else {
        throw Mismatch("unexpected collection type " + name);
    }
    Object **data = reinterpret_cast<Object **>(reinterpret_cast<uint8_t *>(array) + 4 * sizeof(void *));
    out.assign(data, data + size);
    return out;
}

// The Button on the object of `o` (a GameObject or a component), nullptr when
// it has none or is inactive.
Object *button_of(Object *o) {
    Handle go = g_ui->game_object_or_self(o);
    if (!go || !g_ui->active_in_hierarchy(go)) return nullptr;
    return invoke(method(g_classes->GameObject, "GetComponent", 1, {"System.Type"}), go,
                  {engine::type_object(g_inv.button)});
}

// The shown options of a list: their names and buttons.
void options_of(Object *list, std::vector<std::string> &names, std::vector<Object *> &buttons) {
    for (Object *option : elements(field_object(list, g_inv.option_buttons))) {
        if (!option) continue;
        Object *where = g_inv.option_object ? field_object(option, g_inv.option_object) : nullptr;
        Object *button = button_of(where ? where : option);
        if (!button) continue;
        String *name = nullptr;
        il2cpp::il2cpp_field_get_value(option, g_inv.option_name, &name);
        names.push_back(engine::to_utf8(name));
        buttons.push_back(button);
    }
}

bool pressed(Object *player, String *action) {
    return engine::unbox<bool>(
        invoke(method(g_inv.player, "GetButtonDown", 1, {"System.String"}), player, {action}));
}

// The game's Rewired player ("Player0"), nullptr when there is none yet.
Object *rewired_player() {
    Object *players = invoke(method(g_inv.re_input, "get_players", 0), nullptr);
    return players ? invoke(method(g_inv.player_helper, "GetPlayer", 1, {"System.String"}), players,
                            {g_inv.player_name})
                   : nullptr;
}

// Selects `target` with EventSystem.SetSelectedGameObject, after the frame
// callback returns (FR-UI-51c).
void select_later(Handle target, const std::string &what) {
    g_log.write(Level::Debug, "investigation: " + what);
    il2cpp::GCHandle handle = il2cpp::il2cpp_gchandle_new(static_cast<Object *>(target), false);
    g_deferred.push_back([handle] {
        Object *go = il2cpp::il2cpp_gchandle_get_target(handle);
        il2cpp::il2cpp_gchandle_free(handle);
        if (!go || !g_ui->alive(go) || !g_ui->active_in_hierarchy(go)) return;
        try {
            Object *system = invoke(method(g_inv.event_system, "get_current", 0), nullptr);
            if (!system) return;
            invoke(method(g_inv.event_system, "SetSelectedGameObject", 1, {"UnityEngine.GameObject"}), system, {go});
        } catch (const std::exception &e) {
            g_inv.selection_ready = false;
            g_runtime->global_failed(kInvestigationSelection, e.what());
        }
    });
}

// Holds `go`, the last selection outside the evidence menu (FR-UI-51c);
// nullptr lets go.
void hold_before_menu(Handle go) {
    if (g_inv.before_menu) il2cpp::il2cpp_gchandle_free(g_inv.before_menu);
    g_inv.before_menu = go ? il2cpp::il2cpp_gchandle_new(static_cast<Object *>(go), false) : 0;
}

// The evidence menu closed with Cancel (FR-UI-51c, nav::MenuReturn): on a
// prompt the game doesn't build anew (the courtroom's lone "Present"), nothing
// is selected afterwards; what was selected before the menu opened is
// selected again. `selected` is the selection; a hidden one counts as none.
void return_from_menu_step(Handle selected);
void return_from_menu(Handle selected) {
    if (!g_inv.return_ready) return;
    try {
        return_from_menu_step(selected);
    } catch (const std::exception &e) {
        // Only this return stops; the rest of the option memory stays.
        g_inv.return_ready = false;
        g_log.write(Level::Error, std::string("investigation_selection: evidence menu return stopped: ") + e.what());
    }
}

// The path of `go` from its root, for the debug log.
std::string debug_path(Handle go) {
    if (!go) return "nothing";
    std::string path;
    for (Handle h = go; h; h = g_ui->parent(h)) path = g_ui->name(h) + (path.empty() ? "" : "/" + path);
    return "'" + path + "'";
}

void return_from_menu_step(Handle selected) {
    bool shown = selected && g_ui->active_in_hierarchy(selected);
    bool in_menu = shown && g_inv.selected_in_menu;
    bool cancel = false;
    if (in_menu || g_inv.was_in_menu) {
        Object *player = rewired_player();
        cancel = player && pressed(player, g_inv.cancel);
    }
    bool debug = g_log.debug();
    if (debug && in_menu && cancel) g_log.write(Level::Debug, "investigation: Cancel in the evidence menu");
    if (debug && g_inv.was_in_menu && !in_menu)
        g_log.write(Level::Debug, std::string("investigation: left the evidence menu (Cancel this frame: ") +
                                      (cancel ? "yes" : "no") + ") to " +
                                      (shown ? debug_path(selected) : selected ? "a hidden " + debug_path(selected)
                                                                               : std::string("nothing")));
    g_inv.was_in_menu = in_menu;
    bool due = g_inv.menu_return.frame(in_menu, cancel, !shown);
    bool first = due && !g_inv.return_due;
    g_inv.return_due = due;
    if (!due) return;
    Handle target = g_inv.before_menu ? il2cpp::il2cpp_gchandle_get_target(g_inv.before_menu) : nullptr;
    if (!target || !g_ui->alive(target) || !g_ui->active_in_hierarchy(target)) {
        if (first)
            g_log.write(Level::Debug, std::string("investigation: evidence menu cancelled, nothing to select again (") +
                                          (target ? "the selection before is gone or hidden)" : "no selection before)"));
        return;
    }
    select_later(target, "evidence menu cancelled, selecting " + debug_path(target) + " again");
}

// Presses `button` like A on it, after the frame callback returns.
void press(Object *button, const std::string &what) {
    g_log.write(Level::Debug, "investigation: " + what);
    il2cpp::GCHandle handle = il2cpp::il2cpp_gchandle_new(button, false);
    g_deferred.push_back([handle] {
        Object *b = il2cpp::il2cpp_gchandle_get_target(handle);
        il2cpp::il2cpp_gchandle_free(handle);
        if (!b) return;
        void *no_event = nullptr;
        invoke(method(g_inv.button, "OnSubmit", 1), b, {no_event});
    });
}

// The screen at or above the selection: its component and kind.
Object *screen_of(Handle selected, Screen &kind) {
    const std::pair<Comp, Screen> kinds[] = {{Comp::MoveLocationMenu, Screen::Move},
                                             {Comp::BasicDialogueChoice, Screen::Choice},
                                             {Comp::OptionButtonList, Screen::Options}};
    for (const auto &k : kinds)
        if (Object *screen = g_ui->enclosing(selected, k.first)) {
            kind = k.second;
            return screen;
        }
    kind = Screen::None;
    return nullptr;
}

bool shortcuts_on() { return g_inv.ready && g_runtime->global_enabled(kInvestigationShortcuts); }
bool selection_on() { return g_inv.selection_ready && g_runtime->global_enabled(kInvestigationSelection); }

// The option memory's step (FR-UI-51c), once per Unity frame: `selected` is the
// selection, on the choice when g_inv.screen says so.
void remember_option(Handle selected) {
    if (!selection_on()) return;
    try {
        bool in_list = selected && g_inv.screen_id && g_inv.screen == Screen::Options;
        std::vector<std::string> names;
        std::vector<Object *> buttons;
        std::string current;
        if (in_list) {
            Screen kind = Screen::None;
            Object *screen = screen_of(selected, kind);
            in_list = screen && kind == Screen::Options;
            if (in_list) options_of(screen, names, buttons);
            for (size_t i = 0; i < buttons.size() && current.empty(); ++i) {
                Handle go = g_ui->game_object_of(buttons[i]);
                if (go && is_below(selected, go)) current = names[i];
            }
        }
        std::string before = g_inv.memory.remembered();
        int i = g_inv.memory.frame(in_list, current, names);
        if (g_inv.memory.remembered() != before)
            g_log.write(Level::Debug, "investigation: remembered '" + g_inv.memory.remembered() + "'");
        return_from_menu(selected);
        if (i < 0) return;
        Handle target = g_ui->game_object_of(buttons[static_cast<size_t>(i)]);
        if (target) select_later(target, "back on the choice, selecting '" + names[static_cast<size_t>(i)] + "'");
    } catch (const std::exception &e) {
        // Only the option memory stops; the shortcuts stay.
        g_inv.selection_ready = false;
        g_runtime->global_failed(kInvestigationSelection, e.what());
    }
}

void investigation_frame() {
    bool shortcuts = shortcuts_on();
    if (!shortcuts && !selection_on()) return;
    bool tracked = false;  // past the part both features use
    try {
        // The frame callback can run more than once per Unity frame; the
        // buttons are read once per frame, so a press acts once.
        int frame = engine::unbox<int32_t>(invoke(method(g_inv.time, "get_frameCount", 0), nullptr));
        if (frame == g_inv.frame) return;
        g_inv.frame = frame;
        int previous = g_inv.previous_screen_id;
        g_inv.previous_screen_id = 0;
        Handle selected = g_ui->selected();
        if (!selected) {
            if (g_inv.selected_id && g_log.debug()) g_log.write(Level::Debug, "investigation: selection nothing");
            g_inv.selected_id = g_inv.screen_id = 0;
            g_inv.selected_in_menu = false;
            remember_option(nullptr);
            return;
        }
        int id = g_ui->instance_id(selected);
        if (id != g_inv.selected_id) {
            // The selection moved: find its screen again.
            g_inv.selected_id = id;
            Handle screen = g_ui->game_object_of(screen_of(selected, g_inv.screen));
            g_inv.screen_id = screen ? g_ui->instance_id(screen) : 0;
            bool was_in_menu = g_inv.selected_in_menu;
            g_inv.selected_in_menu = g_inv.return_ready && g_ui->enclosing(selected, Comp::ItemMenu) != nullptr;
            if (g_inv.return_ready && selection_on()) {
                if (g_inv.selected_in_menu) {
                    if (was_in_menu) g_inv.menu_return.moved();
                } else if (g_ui->active_in_hierarchy(selected)) {
                    hold_before_menu(selected);
                }
            }
            if (g_log.debug()) {
                static const char *const kinds[] = {"none", "choice list", "move", "dialogue choice"};
                g_log.write(Level::Debug, "investigation: selection " + debug_path(selected) + " (screen " +
                                              kinds[static_cast<int>(g_inv.screen)] +
                                              (g_inv.selected_in_menu ? ", in the evidence menu" : "") +
                                              (g_ui->active_in_hierarchy(selected) ? "" : ", hidden") + ")");
            }
        }
        tracked = true;
        remember_option(selected);
        if (!shortcuts || !g_inv.screen_id) return;
        g_inv.previous_screen_id = g_inv.screen_id;
        // Only on a screen that already had the focus last frame: a menu closed
        // with Start or B this frame must not press here as well.
        if (previous != g_inv.screen_id) return;
        if (!controller_mode(g_inv.mode_instance, g_inv.mode_active)) return;
        Object *player = rewired_player();
        if (!player) return;
        bool options = g_inv.screen == Screen::Options;
        bool start = options && pressed(player, g_inv.open_menus);
        bool back = !options && pressed(player, g_inv.cancel);
        if (!start && !back) return;
        Screen kind = Screen::None;
        Object *screen = screen_of(selected, kind);
        if (!screen || kind != g_inv.screen) return;
        if (back) {
            // Shown only where going back is possible (not in plain dialogue choices).
            bool move = kind == Screen::Move;
            Object *button = button_of(field_object(screen, move ? g_inv.cancel_button : g_inv.back_button));
            if (button) press(button, move ? "B on Move: Cancel" : "B on a choice: Back");
            return;
        }
        std::vector<std::string> names;
        std::vector<Object *> buttons;
        options_of(screen, names, buttons);
        std::string all;
        for (const std::string &n : names) all += (all.empty() ? "'" : ", '") + n + "'";
        if (all != g_inv.logged_options) {
            g_inv.logged_options = all;
            g_log.write(Level::Debug, "investigation: options " + (all.empty() ? std::string("none") : all));
        }
        int i = nav::shortcut_target(names, "Menus");
        // The option memory keeps the option selected before (FR-UI-51c).
        if (i >= 0) press(buttons[static_cast<size_t>(i)], "Start: Menus");
    } catch (const std::exception &e) {
        // Only these features stop; the directional navigation stays. An error
        // while finding the screen stops both, one while reading Start or B
        // only the shortcuts.
        if (g_inv.ready) g_runtime->global_failed(kInvestigationShortcuts, e.what());
        g_inv.ready = false;
        if (!tracked) {
            if (g_inv.selection_ready) g_runtime->global_failed(kInvestigationSelection, e.what());
            g_inv.selection_ready = false;
        }
    }
}

bool install_story_hooks(std::string &travel_reason);
bool resolve_input(std::string &reason);
void install_shortcuts();

// Resolves what the shortcuts (FR-UI-51a) and the option memory (FR-UI-51c)
// use; either stays off without its part (reported), and the directional
// navigation is unaffected.
void install_investigation() {
    bool shortcuts = g_runtime->global_enabled(kInvestigationShortcuts);
    bool selection = g_runtime->global_enabled(kInvestigationSelection);
    if (!shortcuts && !selection) return;
    Investigation &v = g_inv;
    auto both = [&](const std::string &reason) {
        if (shortcuts) g_runtime->global_failed(kInvestigationShortcuts, reason);
        if (selection) g_runtime->global_failed(kInvestigationSelection, reason);
    };
    // What both use: the screens, the options and the frame count.
    v.button = g_classes->comp[static_cast<int>(Comp::Button)];
    Class *list = g_classes->comp[static_cast<int>(Comp::OptionButtonList)];
    Class *move = g_classes->comp[static_cast<int>(Comp::MoveLocationMenu)];
    Class *choice = g_classes->comp[static_cast<int>(Comp::BasicDialogueChoice)];
    Class *option = engine::find_class("Courtroom", "OptionButton");
    v.time = engine::find_class("UnityEngine", "Time");
    auto field = [](Class *k, const char *name) { return il2cpp::il2cpp_class_get_field_from_name(k, name); };
    if (!v.button || !list || !move || !choice || !option || !v.time) return both("a game or Unity class is missing");
    v.option_buttons = field(list, "optionButtons");
    v.option_name = field(option, "optionName");
    v.option_object = field(option, "gameObj");
    if (!v.option_buttons || !v.option_name) return both("a field of the investigation choice is missing");
    if (!engine::find_method(v.time, "get_frameCount", 0) ||
        !engine::find_method(g_classes->GameObject, "GetComponent", 1, {"System.Type"}))
        return both("a method the investigation features call is missing");
    if (selection) {
        v.event_system = engine::find_class("UnityEngine.EventSystems", "EventSystem");
        if (!v.event_system || !engine::find_method(v.event_system, "get_current", 0) ||
            !engine::find_method(v.event_system, "SetSelectedGameObject", 1, {"UnityEngine.GameObject"})) {
            g_runtime->global_failed(kInvestigationSelection, "EventSystem.SetSelectedGameObject is unavailable");
        } else {
            std::string reason;
            if (!install_story_hooks(reason))
                g_log.write(Level::Warn, "investigation_selection: travelling isn't noticed: " + reason);
            v.selection_ready = true;
            g_runtime->global_applied(kInvestigationSelection);
        }
    }
    std::string input_reason;
    v.input_ready = resolve_input(input_reason);
    if (v.selection_ready) {
        if (!v.input_ready)
            g_log.write(Level::Warn, "investigation_selection: no return after cancelling the evidence menu: " +
                                         input_reason);
        else if (!g_classes->comp[static_cast<int>(Comp::ItemMenu)])
            g_log.write(Level::Warn,
                        "investigation_selection: no return after cancelling the evidence menu: ItemMenu is missing");
        else
            v.return_ready = true;
    }
    if (shortcuts) {
        if (!v.input_ready) g_runtime->global_failed(kInvestigationShortcuts, input_reason);
        else install_shortcuts();
    }
}

// Rewired's player and GetButtonDown, which the shortcuts (FR-UI-51a) and the
// evidence menu return (FR-UI-51c) read.
bool resolve_input(std::string &reason) {
    Investigation &v = g_inv;
    v.re_input = engine::find_class("Rewired", "ReInput");
    v.player = engine::find_class("Rewired", "Player");
    if (!v.re_input || !v.player) {
        reason = "a Rewired class is missing";
        return false;
    }
    const MethodInfo *get_players = engine::find_method(v.re_input, "get_players", 0);
    if (!get_players) {
        reason = "ReInput.players is missing";
        return false;
    }
    const il2cpp::Type *type = il2cpp::il2cpp_method_get_return_type(get_players);
    v.player_helper = type ? il2cpp::il2cpp_class_from_type(type) : nullptr;
    if (!v.player_helper || !engine::find_method(v.player_helper, "GetPlayer", 1, {"System.String"}) ||
        !engine::find_method(v.player, "GetButtonDown", 1, {"System.String"})) {
        reason = "a Rewired method is missing";
        return false;
    }
    v.player_name = pinned_string("Player0");
    v.cancel = pinned_string("Cancel");
    return true;
}

// The shortcuts' own part of install_investigation.
void install_shortcuts() {
    Investigation &v = g_inv;
    auto unavailable = [](const std::string &reason) { g_runtime->global_failed(kInvestigationShortcuts, reason); };
    Class *move = g_classes->comp[static_cast<int>(Comp::MoveLocationMenu)];
    Class *choice = g_classes->comp[static_cast<int>(Comp::BasicDialogueChoice)];
    Class *mode = engine::find_class("UIBase", "ControllerModeHandler");
    if (!mode) {
        unavailable("a game class is missing");
        return;
    }
    auto field = [](Class *k, const char *name) { return il2cpp::il2cpp_class_get_field_from_name(k, name); };
    v.cancel_button = field(move, "cancelButton");
    v.back_button = field(choice, "backButton");
    v.mode_instance = field(mode, "instance");
    v.mode_active = field(mode, "controllerActive");
    bool mode_ok = v.mode_active && (is_static(v.mode_active) || (v.mode_instance && is_static(v.mode_instance)));
    if (!v.cancel_button || !v.back_button || !mode_ok) {
        unavailable("a field the shortcuts read is missing");
        return;
    }
    if (!engine::find_method(v.button, "OnSubmit", 1)) {
        unavailable("a method the shortcuts call is missing");
        return;
    }
    v.open_menus = pinned_string("Open Menus");
    v.ready = true;
    g_runtime->global_applied(kInvestigationShortcuts);
}

// --- deduction submit guard (FR-UI-51b) ----------------------------------------------
// A deduction (Courtroom.DeductionPrompt, the sentence put together from parts)
// stays on screen, with its Submit button selected, while dialogue runs over
// it, e.g. after a wrong answer. A (Submit) advances that dialogue, and the
// EventSystem also sends it to the selected button, pressing Submit behind the
// dialogue. The prompt's `awaiting` is set while it waits for an answer
// (RunOptions). A Submit event (Button.OnSubmit) for a button inside a prompt
// is dropped unless, at the previous frame tick, the selection was already in
// that prompt and it was awaiting, so the press that ends the dialogue and
// brings the prompt back in the same frame doesn't submit either. Clicks
// (OnPointerClick) are unchanged. Part of gamepad_navigation, a game fix
// ([features] game_fixes).

struct Deduction {
    Class *button = nullptr;
    il2cpp::FieldInfo *awaiting = nullptr;  // set once installed
    // The prompt at or above the selection (held while it is), by the
    // selection's instance id.
    int selected_id = 0;
    il2cpp::GCHandle prompt = 0;
    bool ready = false;  // that prompt was awaiting an answer at the last frame tick
};
Deduction g_ded;

bool awaiting_answer(Object *prompt) {
    bool awaiting = false;
    il2cpp::il2cpp_field_get_value(prompt, g_ded.awaiting, &awaiting);
    return awaiting;
}

void forget_prompt() {
    if (g_ded.prompt) il2cpp::il2cpp_gchandle_free(g_ded.prompt);
    g_ded.prompt = 0;
    g_ded.selected_id = 0;
    g_ded.ready = false;
}

void deduction_frame() {
    if (!g_ded.awaiting || !g_runtime->global_enabled(kNavigation)) return;
    try {
        g_ded.ready = false;
        Handle selected = g_ui->selected();
        if (!selected) {
            forget_prompt();
            return;
        }
        int id = g_ui->instance_id(selected);
        if (id != g_ded.selected_id) {
            // The selection moved: find its prompt again (a walk up the hierarchy).
            forget_prompt();
            g_ded.selected_id = id;
            if (Object *prompt = g_ui->enclosing(selected, Comp::DeductionPrompt))
                g_ded.prompt = il2cpp::il2cpp_gchandle_new(prompt, false);
        }
        Object *prompt = g_ded.prompt ? il2cpp::il2cpp_gchandle_get_target(g_ded.prompt) : nullptr;
        g_ded.ready = prompt && awaiting_answer(prompt);
    } catch (const std::exception &e) {
        forget_prompt();
        g_ded.awaiting = nullptr;  // only the guard stops
        g_log.write(Level::Error, std::string("deduction submit guard stopped: ") + e.what());
    }
}

// Skip check of Button.OnSubmit: true drops the Submit event.
bool skip_deduction_submit(Object *button) {
    if (!g_ded.awaiting || !g_runtime->global_enabled(kNavigation) || !engine::is_a(button, g_ded.button))
        return false;
    Handle go = g_ui->game_object_of(button);
    Object *prompt = go ? g_ui->enclosing(go, Comp::DeductionPrompt) : nullptr;
    if (!prompt) return false;
    Object *known = g_ded.prompt ? il2cpp::il2cpp_gchandle_get_target(g_ded.prompt) : nullptr;
    if (g_ded.ready && prompt == known && awaiting_answer(prompt)) return false;
    g_log.write(Level::Debug, "deduction: Submit on '" + g_ui->name(go) + "' ignored, no answer awaited");
    return true;
}

// Without its class, field or hook point the guard stays off (a warning); the
// rest of the navigation is unaffected.
void install_deduction() {
    auto unavailable = [](const std::string &reason) {
        g_log.write(Level::Warn, "deduction submit guard unavailable: " + reason);
    };
    Class *prompt = g_classes->comp[static_cast<int>(Comp::DeductionPrompt)];
    g_ded.button = g_classes->comp[static_cast<int>(Comp::Button)];
    if (!prompt || !g_ded.button) {
        unavailable("DeductionPrompt or Button is missing");
        return;
    }
    il2cpp::FieldInfo *awaiting = il2cpp::il2cpp_class_get_field_from_name(prompt, "awaiting");
    if (!awaiting || is_static(awaiting)) {
        unavailable("DeductionPrompt.awaiting is missing");
        return;
    }
    const MethodInfo *on_submit = engine::find_method(g_ded.button, "OnSubmit", 1);
    if (!on_submit || !returns_as_shaped(on_submit, Shape::InstanceObj1)) {
        unavailable(on_submit ? "Button.OnSubmit has an unexpected return type" : "Button.OnSubmit not found");
        return;
    }
    std::string error;
    if (!hook(on_submit, Shape::InstanceObj1, true, nullptr, error, skip_deduction_submit)) {
        unavailable("Button.OnSubmit: " + error);
        return;
    }
    g_ded.awaiting = awaiting;  // last: the guard runs only once installed
    g_log.write(Level::Debug, "deduction submit guard ready");
}

// --- config file (written by the in-game settings tab) ---------------------------

class FileStore : public ConfigStore {
  public:
    explicit FileStore(std::wstring path) : path_(std::move(path)) {}
    bool read(std::string &text) override {
        text.clear();
        if (GetFileAttributesW(path_.c_str()) == INVALID_FILE_ATTRIBUTES) return true;  // missing: empty
        if (read_file(path_, text)) return true;
        g_log.write(Level::Error, "config.ini could not be read; the setting was not saved");
        return false;
    }
    bool write(const std::string &text) override {
        std::wstring tmp = path_ + L".tmp";
        FILE *f = _wfopen(tmp.c_str(), L"wb");
        bool ok = f && std::fwrite(text.data(), 1, text.size(), f) == text.size();
        if (f) ok = std::fclose(f) == 0 && ok;
        ok = ok && MoveFileExW(tmp.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!ok) {
            DeleteFileW(tmp.c_str());
            g_log.write(Level::Error, "config.ini could not be written (error " + std::to_string(GetLastError()) + ")");
            return false;
        }
        g_log.write(Level::Info, "settings changed in the game; saved to config.ini (active at the next start)");
        return true;
    }

  private:
    std::wstring path_;
};
std::unique_ptr<FileStore> g_store;

// Longer autoplay wait (FR-UI-54). With autoplay on, the dialogue controller
// (VisualNovel.DialogueBoxParams) waits `autoDelay` seconds after a line has
// finished before the next line (its DelayNext coroutine). DelayNext itself is
// not hookable: its callers have it inlined. The field is kept at the game's own
// value plus the extra delay from the controller's Update, which Unity calls
// every frame through the method pointer.
struct AutoplayDelay {
    Class *klass = nullptr;
    il2cpp::FieldInfo *field = nullptr;
    // Per controller: the game's own value and the value written last, so a
    // value the game sets itself is picked up and the extra is never added twice.
    std::map<Object *, std::pair<float, float>> seen;
};
AutoplayDelay g_delay;

void on_dialogue_update(Object *self) {
    if (!self || !g_delay.field) return;
    // Update's body may be shared with other classes' Update.
    if (il2cpp::il2cpp_object_get_class(self) != g_delay.klass) return;
    if (!g_runtime->global_enabled(kAutoplayDelay)) return;
    try {
        float current = 0.0f;
        il2cpp::il2cpp_field_get_value(self, g_delay.field, &current);
        auto it = g_delay.seen.find(self);
        if (it != g_delay.seen.end() && it->second.second == current) return;  // already lengthened
        float wanted = current + static_cast<float>(g_runtime->settings().autoplay_delay);
        il2cpp::il2cpp_field_set_value(self, g_delay.field, &wanted);
        g_delay.seen[self] = {current, wanted};
        char line[96];
        std::snprintf(line, sizeof(line), "autoplay_delay: autoplay wait %.2f s -> %.2f s", current, wanted);
        g_log.write(Level::Info, line);
    } catch (const std::exception &e) {
        g_runtime->global_failed(kAutoplayDelay, e.what());
    }
}

void install_autoplay_delay() {
    if (!g_runtime->global_enabled(kAutoplayDelay)) return;
    auto fail = [](const std::string &reason) { g_runtime->global_failed(kAutoplayDelay, reason); };
    Class *k = engine::find_class("VisualNovel", "DialogueBoxParams");
    if (!k) return fail("DialogueBoxParams not found");
    il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(k, "autoDelay");
    if (!f) return fail("DialogueBoxParams.autoDelay not found");
    char *t = il2cpp::il2cpp_type_get_name(il2cpp::il2cpp_field_get_type(f));
    std::string type = t ? t : "";
    if (t) il2cpp::il2cpp_free(t);
    if (type != "System.Single") return fail("DialogueBoxParams.autoDelay is " + type + ", not a float");
    const MethodInfo *m = engine::find_method(k, "Update", 0);
    if (!m || !returns_as_shaped(m, Shape::Instance0))
        return fail(std::string("DialogueBoxParams.Update ") + (m ? "has an unexpected return type" : "not found"));
    std::string error;
    if (!hook(m, Shape::Instance0, true, on_dialogue_update, error)) return fail("DialogueBoxParams.Update: " + error);
    g_delay.klass = k;
    g_delay.field = f;
    g_log.write(Level::Debug, "hooked DialogueBoxParams.Update");
    g_runtime->global_applied(kAutoplayDelay);
}

// --- skip read text (FR-UI-55) --------------------------------------------------------
// The dialogue controller (VisualNovel.DialogueBoxParams, a plain object that
// its owner updates every frame) shows one Yarn line at a time: `currentLine`
// (Yarn.Unity.LocalizedLine, id in `TextID`, tags in `Metadata`), `isTyping`
// while it is revealed, then `awaitConfirm` until the player continues. A line
// shown in full is recorded in seen_lines.txt (project and line id). While a
// skip input is held (LT, Ctrl, the middle mouse button, or the mouse held on
// the "skip" button that the mod adds to the dialogue and narrator boxes'
// toolbar) and the line was read before it started, the prefix of the
// controller's Update finishes the reveal (SuperTextMesh.SkipToEnd, as B does)
// and then continues (GoNext, as A does), one step per frame. Lines with the
// game's no-skip tag, the testimony box, choices and every other screen that
// shows no line waiting for the player are never skipped.

struct SkipSeen {
    Class *params = nullptr, *box = nullptr, *line = nullptr, *stm = nullptr, *state = nullptr, *button = nullptr,
          *image = nullptr, *sprite = nullptr, *toolbar_button = nullptr, *input_glyph = nullptr,
          *click_event = nullptr, *mode = nullptr, *resources = nullptr;
    il2cpp::FieldInfo *current_line = nullptr, *typing = nullptr, *awaiting = nullptr, *autoplay = nullptr,
                      *next_dialogue = nullptr, *box_name = nullptr,
                      *current_box = nullptr, *text_id = nullptr, *metadata = nullptr, *display = nullptr,
                      *state_instance = nullptr, *project = nullptr, *mode_instance = nullptr,
                      *mode_active = nullptr, *glyph_empty = nullptr;
    const MethodInfo *go_next = nullptr, *skip_to_end = nullptr, *is_pressed = nullptr, *gui_visible = nullptr;
    std::string no_skip_tag, dialogue_box, narrator_box;
    std::wstring file;
    skip::SeenLines seen;
    // The line shown now.
    Object *line_object = nullptr;
    std::string key;
    bool line_seen = false, no_skip = false, saw_typing = false, marked = false, advanced = false, finished = false;
    int waiting_frames = 0;
    // Toolbar button: the sprites (pinned) and what the icon shows now.
    il2cpp::GCHandle lt_sprite = 0, empty_sprite = 0;
    int icon_shown = -1;  // 1 = LT, 0 = empty
    int last_pad = -1;    // controller mode at the last icon update
    std::string blocked;  // the reason skipping is off while held, as last logged
    std::string error;    // the last error of a frame, logged once
    std::set<int> button_failed;  // boxes (instance ids) whose skip button could not be added
};
SkipSeen g_skip;

struct XInputPad {
    WORD buttons;
    BYTE left_trigger, right_trigger;
    SHORT lx, ly, rx, ry;
};
struct XInputState {
    DWORD packet;
    XInputPad pad;
};
constexpr BYTE kTriggerThreshold = 30;  // XINPUT_GAMEPAD_TRIGGER_THRESHOLD

// XInput, loaded at run time; shared by skipping (LT) and the right stick.
// Steam Input (also under Proton) presents controllers as XInput pads.
struct Pads {
    using GetState = DWORD(WINAPI *)(DWORD, void *);
    GetState xinput = nullptr;
    bool loaded = false;
    DWORD checked_at = 0;
    bool connected[4] = {};
    // The last poll, over all connected pads.
    bool left_trigger = false;
    bool left_busy = false;  // a left stick pushed or a D-pad button held
    SHORT rx = 0, ry = 0;    // the pad whose right stick is tilted furthest
};
constexpr int kLeftThumbDeadzone = 7849;  // XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE
constexpr WORD kDpadButtons = 0x000F;     // XINPUT_GAMEPAD_DPAD_UP | _DOWN | _LEFT | _RIGHT
Pads g_pads;

// Reads every connected pad. A missing pad is polled only every two seconds:
// querying one is slow. False when XInput is unavailable.
bool poll_pads() {
    Pads &p = g_pads;
    if (!p.loaded) {
        p.loaded = true;
        for (const wchar_t *dll : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
            if (HMODULE h = LoadLibraryW(dll)) {
                p.xinput = reinterpret_cast<Pads::GetState>(reinterpret_cast<void *>(GetProcAddress(h, "XInputGetState")));
                if (p.xinput) break;
            }
        }
        if (!p.xinput) g_log.write(Level::Warn, "XInput is unavailable: LT does not skip, the right stick does not move");
    }
    p.left_trigger = p.left_busy = false;
    p.rx = p.ry = 0;
    if (!p.xinput) return false;
    DWORD now = GetTickCount();
    bool rescan = now - p.checked_at > 2000;
    if (rescan) p.checked_at = now;
    long best = -1;
    for (DWORD i = 0; i < 4; ++i) {
        if (!p.connected[i] && !rescan) continue;
        XInputState st{};
        p.connected[i] = p.xinput(i, &st) == ERROR_SUCCESS;
        if (!p.connected[i]) continue;
        p.left_trigger = p.left_trigger || st.pad.left_trigger > kTriggerThreshold;
        p.left_busy = p.left_busy || (st.pad.buttons & kDpadButtons) || st.pad.lx > kLeftThumbDeadzone ||
                      st.pad.lx < -kLeftThumbDeadzone || st.pad.ly > kLeftThumbDeadzone ||
                      st.pad.ly < -kLeftThumbDeadzone;
        long tilt = static_cast<long>(st.pad.rx) * st.pad.rx + static_cast<long>(st.pad.ry) * st.pad.ry;
        if (tilt > best) {
            best = tilt;
            p.rx = st.pad.rx;
            p.ry = st.pad.ry;
        }
    }
    return true;
}

// LT on any XInput pad.
bool left_trigger_held() { return poll_pads() && g_pads.left_trigger; }

bool game_in_front() {
    HWND w = GetForegroundWindow();
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

// --- right stick (FR-UI-51d) ------------------------------------------------------
// The right stick moves the selection like the left stick and the D-pad. The
// game binds it to no UI action, so the mod sends the move itself, as the
// game's input module (Rewired's RewiredStandaloneInputModule) does for the
// left stick: an AxisEventData with the direction, delivered to the selected
// object's IMoveHandlers (ExecuteEvents.Execute), i.e. Selectable.OnMove, which
// finds the target through FindSelectableOn... (and so through the navigation
// fix). Repeats while held use the module's own delay and rate. Only while the
// left stick and the D-pad are at rest, so the two never add up. Reported as
// right_stick ([features] navigation).

constexpr int kRightThumbDeadzone = 8689;  // XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE

struct RightStick {
    bool ready = false;
    Class *time = nullptr, *event_system = nullptr, *axis_data = nullptr, *move_handler = nullptr,
          *behaviour = nullptr, *module = nullptr;  // module: optional
    il2cpp::FieldInfo *current_module = nullptr, *move_dir = nullptr, *move_vector = nullptr,
                      *repeat_delay = nullptr, *per_second = nullptr;
    const MethodInfo *get_components = nullptr;  // GetComponents(Type), else GetComponent(Type)
    // With nothing selected: the game's SelectObjOnInput, which selects on the
    // bound move input, else the EventSystem's first selection. All optional.
    Class *select_on_input = nullptr;
    const MethodInfo *select_last = nullptr, *select_default = nullptr, *find_objects = nullptr,
                     *first_selected = nullptr, *set_selected = nullptr;
    bool timing_read = false;
    float delay = 0.5f, rate = 10.0f;  // the module's m_RepeatDelay, m_InputActionsPerSecond
    int frame = -1;                    // the Unity frame last polled
    nav::StickRepeat repeat;
};
RightStick g_rs;

const char *dir_name(nav::Dir d) {
    switch (d) {
        case nav::Dir::Left: return "left";
        case nav::Dir::Right: return "right";
        case nav::Dir::Up: return "up";
        case nav::Dir::Down: return "down";
    }
    return "?";
}

// The input module's repeat timing, once it exists.
void read_repeat_timing(Object *system) {
    RightStick &r = g_rs;
    Object *module = field_object(system, r.current_module);
    if (!module) return;  // read again later
    r.timing_read = true;
    if (!r.module || !engine::is_a(module, r.module) || !r.repeat_delay || !r.per_second) {
        g_log.write(Level::Info, "right stick: input module " + engine::class_name(module) +
                                     ", using the default repeat timing");
        return;
    }
    float delay = 0, rate = 0;
    il2cpp::il2cpp_field_get_value(module, r.repeat_delay, &delay);
    il2cpp::il2cpp_field_get_value(module, r.per_second, &rate);
    if (delay >= 0 && delay < 5) r.delay = delay;
    if (rate > 0 && rate < 100) r.rate = rate;
    g_log.write(Level::Info, "right stick: repeat after " + std::to_string(r.delay) + " s, then " +
                                 std::to_string(r.rate) + " per second");
}

Object *current_selection(Object *system) {
    Object *go = invoke(method(g_rs.event_system, "get_currentSelectedGameObject", 0), system);
    return go && g_ui->alive(go) && g_ui->active_in_hierarchy(go) ? go : nullptr;
}

std::string object_name(Object *o) {
    return engine::to_utf8(reinterpret_cast<String *>(invoke(method(g_classes->Object, "get_name", 0), o)));
}

// With nothing selected, a push selects as the left stick's does: through the
// game's SelectObjOnInput scripts (their last selection, else their object),
// else the EventSystem's first selection.
void select_something(Object *system) {
    RightStick &r = g_rs;
    std::string how;
    if (r.select_on_input && r.find_objects && (r.select_last || r.select_default)) {
        int32_t sort = 0;  // FindObjectsSortMode.None
        Object *all = invoke(r.find_objects, nullptr, {engine::type_object(r.select_on_input), &sort});
        for (Object *script : elements(all)) {
            if (!script || !engine::unbox<bool>(invoke(method(r.behaviour, "get_isActiveAndEnabled", 0), script)))
                continue;
            if (r.select_last) {
                invoke(r.select_last, script);
                if (current_selection(system)) {
                    how = "SelectObjOnInput.SelectLastSelection";
                    break;
                }
            }
            if (r.select_default) {
                invoke(r.select_default, script);
                if (current_selection(system)) {
                    how = "SelectObjOnInput.SelectGameObj";
                    break;
                }
            }
        }
    }
    if (how.empty() && r.first_selected && r.set_selected) {
        Object *first = invoke(r.first_selected, system);
        if (first && g_ui->alive(first) && g_ui->active_in_hierarchy(first)) {
            invoke(r.set_selected, system, {first});
            if (current_selection(system)) how = "EventSystem.firstSelectedGameObject";
        }
    }
    Object *now = current_selection(system);
    g_log.write(Level::Debug, now ? "right stick: nothing selected, selected " + object_name(now) + " (" + how + ")"
                                  : std::string("right stick: nothing selected, nothing to select"));
}

// One move of the selection, as the input module sends it.
void send_move(nav::Dir dir) {
    RightStick &r = g_rs;
    Object *system = invoke(method(r.event_system, "get_current", 0), nullptr);
    if (!system) return;
    if (!engine::unbox<bool>(invoke(method(r.event_system, "get_sendNavigationEvents", 0), system))) return;
    Object *selected = current_selection(system);
    if (!selected) {
        select_something(system);
        return;
    }
    Object *data = il2cpp::il2cpp_object_new(r.axis_data);
    invoke(method(r.axis_data, ".ctor", 1, {"UnityEngine.EventSystems.EventSystem"}), data, {system});
    // UnityEngine.EventSystems.MoveDirection
    int32_t move_dir = dir == nav::Dir::Left ? 0 : dir == nav::Dir::Up ? 1 : dir == nav::Dir::Right ? 2 : 3;
    engine::Vector2 vector{dir == nav::Dir::Left ? -1.0f : dir == nav::Dir::Right ? 1.0f : 0.0f,
                           dir == nav::Dir::Down ? -1.0f : dir == nav::Dir::Up ? 1.0f : 0.0f};
    il2cpp::il2cpp_field_set_value(data, r.move_dir, &move_dir);
    il2cpp::il2cpp_field_set_value(data, r.move_vector, &vector);
    Object *type = engine::type_object(r.move_handler);
    std::vector<Object *> handlers;
    if (r.get_components) {
        handlers = elements(invoke(r.get_components, selected, {type}));
    } else if (Object *one = invoke(method(g_classes->GameObject, "GetComponent", 1, {"System.Type"}), selected, {type})) {
        handlers.push_back(one);
    }
    g_log.write(Level::Debug, std::string("right stick: ") + dir_name(dir) + " from " + object_name(selected));
    for (Object *h : handlers) {
        if (!h) continue;
        // ExecuteEvents sends only to active and enabled behaviours.
        if (engine::is_a(h, r.behaviour) &&
            !engine::unbox<bool>(invoke(method(r.behaviour, "get_isActiveAndEnabled", 0), h)))
            continue;
        Class *k = il2cpp::il2cpp_object_get_class(h);
        const MethodInfo *on_move =
            engine::find_method(k, "OnMove", 1, {"UnityEngine.EventSystems.AxisEventData"});
        if (!on_move) on_move = engine::find_method(k, "UnityEngine.EventSystems.IMoveHandler.OnMove", 1);
        if (!on_move) throw Mismatch(engine::class_name(h) + " has no OnMove");
        invoke(on_move, h, {data});
    }
}

void right_stick_frame() {
    RightStick &r = g_rs;
    if (!r.ready || !g_runtime->global_enabled(kRightStick)) return;
    try {
        // The frame callback can run more than once per Unity frame.
        int frame = engine::unbox<int32_t>(invoke(method(r.time, "get_frameCount", 0), nullptr));
        if (frame == r.frame) return;
        r.frame = frame;
        if (!r.timing_read) {
            if (Object *system = invoke(method(r.event_system, "get_current", 0), nullptr)) read_repeat_timing(system);
        }
        float x = 0, y = 0;
        if (game_in_front() && poll_pads() && !g_pads.left_busy) {
            x = nav::stick_axis(g_pads.rx, kRightThumbDeadzone);
            y = nav::stick_axis(g_pads.ry, kRightThumbDeadzone);  // up is positive, as in the UI
        }
        nav::Dir dir = nav::Dir::Up;
        if (!r.repeat.frame(x, y, static_cast<double>(GetTickCount64()) / 1000.0, r.delay, r.rate, dir)) return;
        // After the frame callback, outside `guarded`: the navigation fix's
        // FindSelectableOn... filter doesn't run while a hook is busy.
        g_deferred.push_back([dir] {
            if (!g_rs.ready || !g_runtime->global_enabled(kRightStick)) return;
            try {
                send_move(dir);
            } catch (const std::exception &e) {
                g_rs.ready = false;
                g_runtime->global_failed(kRightStick, e.what());
            }
        });
    } catch (const std::exception &e) {
        r.ready = false;
        g_runtime->global_failed(kRightStick, e.what());
    }
}

void dump_class(Class *k, const std::string &item, Level level);

// The fallbacks for a push with nothing selected; each is optional.
void install_select_fallbacks() {
    RightStick &r = g_rs;
    r.select_on_input = engine::find_class_any("SelectObjOnInput");
    if (r.select_on_input) {
        r.select_last = engine::find_method(r.select_on_input, "SelectLastSelection", 0);
        r.select_default = engine::find_method(r.select_on_input, "SelectGameObj", 0);
        // Only plain methods: a coroutine would need StartCoroutine and select later.
        if (r.select_last && !returns_as_shaped(r.select_last, Shape::Instance0)) r.select_last = nullptr;
        if (r.select_default && !returns_as_shaped(r.select_default, Shape::Instance0)) r.select_default = nullptr;
        // What the script reads, for checking its choice against the left stick's.
        dump_class(r.select_on_input,
                   std::string(il2cpp::il2cpp_class_get_namespace(r.select_on_input)) + ".SelectObjOnInput",
                   Level::Debug);
    }
    r.find_objects = engine::find_method(g_classes->Object, "FindObjectsByType", 2,
                                         {"System.Type", "UnityEngine.FindObjectsSortMode"});
    r.first_selected = engine::find_method(r.event_system, "get_firstSelectedGameObject", 0);
    r.set_selected = engine::find_method(r.event_system, "SetSelectedGameObject", 1, {"UnityEngine.GameObject"});
    g_log.write(Level::Debug, std::string("right stick: with nothing selected: SelectObjOnInput ") +
                                  (r.select_on_input && r.find_objects && (r.select_last || r.select_default)
                                       ? (r.select_last && r.select_default ? "yes" : "partly")
                                       : "no") +
                                  ", firstSelectedGameObject " + (r.first_selected && r.set_selected ? "yes" : "no"));
}

void install_right_stick() {
    if (!g_runtime->global_enabled(kRightStick)) return;
    auto fail = [](const std::string &reason) { g_runtime->global_failed(kRightStick, reason); };
    RightStick &r = g_rs;
    r.time = engine::find_class("UnityEngine", "Time");
    r.event_system = engine::find_class("UnityEngine.EventSystems", "EventSystem");
    r.axis_data = engine::find_class("UnityEngine.EventSystems", "AxisEventData");
    r.move_handler = engine::find_class("UnityEngine.EventSystems", "IMoveHandler");
    r.behaviour = engine::find_class("UnityEngine", "Behaviour");
    r.module = engine::find_class("Rewired.Integration.UnityUI", "RewiredStandaloneInputModule");
    if (!r.time || !r.event_system || !r.axis_data || !r.move_handler || !r.behaviour) {
        fail("a Unity class is missing");
        return;
    }
    auto field = [](Class *k, const char *name) { return il2cpp::il2cpp_class_get_field_from_name(k, name); };
    r.current_module = field(r.event_system, "m_CurrentInputModule");
    r.move_dir = field(r.axis_data, "<moveDir>k__BackingField");
    r.move_vector = field(r.axis_data, "<moveVector>k__BackingField");
    if (r.module) {
        r.repeat_delay = field(r.module, "m_RepeatDelay");
        r.per_second = field(r.module, "m_InputActionsPerSecond");
    }
    if (!r.current_module || !r.move_dir || !r.move_vector) {
        fail("a field the feature uses is missing");
        return;
    }
    if (!engine::find_method(r.time, "get_frameCount", 0) || !engine::find_method(r.event_system, "get_current", 0) ||
        !engine::find_method(r.event_system, "get_sendNavigationEvents", 0) ||
        !engine::find_method(r.event_system, "get_currentSelectedGameObject", 0) ||
        !engine::find_method(r.axis_data, ".ctor", 1, {"UnityEngine.EventSystems.EventSystem"}) ||
        !engine::find_method(r.behaviour, "get_isActiveAndEnabled", 0) ||
        !engine::find_method(g_classes->GameObject, "GetComponent", 1, {"System.Type"})) {
        fail("a method the feature calls is missing");
        return;
    }
    r.get_components = engine::find_method(g_classes->GameObject, "GetComponents", 1, {"System.Type"});
    if (!r.get_components) g_log.write(Level::Info, "right stick: GameObject.GetComponents(Type) is missing; "
                                                    "moves go to the first move handler");
    install_select_fallbacks();
    r.ready = true;
    g_runtime->global_applied(kRightStick);
}

Object *component_on(Handle go, Class *k) {
    return go ? invoke(method(g_classes->GameObject, "GetComponent", 1, {"System.Type"}), go, {engine::type_object(k)})
              : nullptr;
}

void destroy_component(Object *component) {
    if (component) invoke(method(g_classes->Object, "DestroyImmediate", 1, {"UnityEngine.Object"}), nullptr, {component});
}

std::string static_string(Class *k, const char *name) {
    il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(k, name);
    if (!f) throw Mismatch(std::string("DialogueBoxParams.") + name + " not found");
    String *value = nullptr;
    il2cpp::il2cpp_field_static_get_value(f, &value);
    return engine::to_utf8(value);
}

// The game's controller glyph for LT (the controller glyphs are loaded with the
// game's input glyphs). Searched only when `search` is set: the search walks
// every loaded sprite.
Object *lt_sprite(bool search) {
    SkipSeen &k = g_skip;
    if (k.lt_sprite) return il2cpp::il2cpp_gchandle_get_target(k.lt_sprite);
    if (!search) return nullptr;
    Object *all = invoke(method(k.resources, "FindObjectsOfTypeAll", 1, {"System.Type"}), nullptr,
                         {engine::type_object(k.sprite)});
    for (Object *s : elements(all)) {
        if (s && engine::to_utf8(reinterpret_cast<String *>(invoke(method(g_classes->Object, "get_name", 0), s))) ==
                     "T_X_LT_Alt") {
            k.lt_sprite = il2cpp::il2cpp_gchandle_new(s, false);
            g_log.write(Level::Debug, "skip_seen: found the LT glyph");
            return s;
        }
    }
    // Searched again when a box is set up or the input mode changes.
    return nullptr;
}

// Adds "skip" to the box's toolbar: a copy of its "auto" button whose click does
// nothing (the mod reads whether it is held down) and whose icon shows LT. The
// copy is made below the mod's inactive holder, so none of its scripts runs
// before the ones that don't belong on it are gone: the label's LocalizedText
// starts loading the localized font when it wakes, and the game's chapter cards
// wait for those loads (EpisodeTitleCard.WaitForLocalizedFontLoad).
void add_skip_button(Handle root) {
    SkipSeen &k = g_skip;
    Handle buttons = g_ui->find(root, "Container/Buttons");
    if (!buttons || g_ui->find(buttons, "LTM Skip")) return;
    Handle autoplay = g_ui->find(buttons, "Auto");
    if (!autoplay) throw Mismatch("the dialogue toolbar has no Auto button");
    Handle b = g_ui->clone(autoplay, g_ui->holder(), "LTM Skip");
    try {
        Handle label = g_ui->find(b, "auto");
        Handle icon = g_ui->find(b, "auto icon");
        Object *button = component_on(b, k.button);
        if (!label || !icon || !button) throw Mismatch("the Auto button has no label, icon or Button");
        destroy_component(component_on(b, k.toolbar_button));
        if (g_ui->has(label, Comp::LocalizedText)) g_ui->remove(label, Comp::LocalizedText);
        Object *glyph = component_on(icon, k.input_glyph);
        if (glyph && !k.empty_sprite) {
            if (Object *empty = field_object(glyph, k.glyph_empty))
                k.empty_sprite = il2cpp::il2cpp_gchandle_new(empty, false);
        }
        destroy_component(glyph);
        // A new, empty click event replaces the copied call to DialogueToolbar.Autoplay.
        Object *event = il2cpp::il2cpp_object_new(k.click_event);
        invoke(method(k.click_event, ".ctor", 0), event);
        invoke(method(k.button, "set_onClick", 1), button, {event});
        g_ui->set_name(label, "skip");
        g_ui->set_name(icon, "skip icon");
        g_ui->set_text(label, "skip");
    } catch (...) {
        g_ui->destroy(b);
        throw;
    }
    // Into the toolbar, right after "auto": the remaining scripts wake now.
    g_ui->set_parent(b, buttons, g_ui->sibling_index(autoplay) + 1);
    k.icon_shown = k.last_pad = -1;
    g_log.write(Level::Debug, "skip_seen: skip button added to " + g_ui->name(root));
}

// The icon shows LT in controller mode and nothing otherwise, like the game's
// own toolbar glyphs; it keeps the size of the Auto button's glyph.
void update_skip_icon(Handle buttons) {
    SkipSeen &k = g_skip;
    Handle icon = g_ui->find(buttons, "LTM Skip/skip icon");
    Handle original = g_ui->find(buttons, "Auto/auto icon");
    if (!icon) return;
    bool pad = controller_mode(k.mode_instance, k.mode_active);
    bool changed = static_cast<int>(pad) != k.last_pad;
    k.last_pad = pad;
    Object *lt = pad ? lt_sprite(changed) : nullptr;
    int shown = lt ? 1 : 0;
    if (original) {
        RectData r = g_ui->rect(icon), o = g_ui->rect(original);
        if (r.sizeDelta.x != o.sizeDelta.x || r.sizeDelta.y != o.sizeDelta.y) {
            r.sizeDelta = o.sizeDelta;
            g_ui->set_rect(icon, r);
        }
    }
    if (shown == k.icon_shown) return;
    k.icon_shown = shown;
    Object *image = component_on(icon, k.image);
    Object *sprite = lt ? lt : (k.empty_sprite ? il2cpp::il2cpp_gchandle_get_target(k.empty_sprite) : nullptr);
    if (image) invoke(method(k.image, "set_sprite", 1), image, {sprite});
    // Without the glyph, the controller hint is written out.
    Handle label = g_ui->find(buttons, "LTM Skip/skip");
    if (label) g_ui->set_text(label, pad && !lt ? "LT skip" : "skip");
}

void append_seen(const std::string &key) {
    FILE *f = _wfopen(g_skip.file.c_str(), L"ab");
    bool ok = f && std::fwrite(key.data(), 1, key.size(), f) == key.size() && std::fputc('\n', f) != EOF;
    if (f) ok = std::fclose(f) == 0 && ok;
    if (!ok) g_log.write(Level::Warn, "skip_seen: seen_lines.txt could not be written");
}

std::string line_key_of(Object *line) {
    String *id = nullptr;
    il2cpp::il2cpp_field_get_value(line, g_skip.text_id, &id);
    std::string project;
    if (g_skip.state_instance && g_skip.project) {
        Object *state = nullptr;
        il2cpp::il2cpp_field_static_get_value(g_skip.state_instance, &state);
        if (state) {
            String *name = nullptr;
            il2cpp::il2cpp_field_get_value(state, g_skip.project, &name);
            project = engine::to_utf8(name);
        }
    }
    return skip::line_key(project, engine::to_utf8(id));
}

// As the game's own test: a tag matches by its name, the part before a ':'.
bool has_tag(Object *line, const std::string &tag) {
    if (tag.empty()) return false;
    for (Object *t : elements(field_object(line, g_skip.metadata))) {
        if (!t) continue;
        std::string s = engine::to_utf8(reinterpret_cast<String *>(t));
        if (s.substr(0, s.find(':')) == tag) return true;
    }
    return false;
}

// Whether a skip input is held, and why not when the dialogue lacks the focus.
bool skip_held(Handle root, Object *box, std::string &blocked) {
    SkipSeen &k = g_skip;
    if (!game_in_front()) return false;
    bool held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) || (GetAsyncKeyState(VK_MBUTTON) & 0x8000) || left_trigger_held();
    if (!held && root && k.is_pressed) {
        Object *button = component_on(g_ui->find(root, "Container/Buttons/LTM Skip"), k.button);
        held = button && engine::unbox<bool>(invoke(k.is_pressed, button));
    }
    if (!held) return false;
    // Not while a menu, the text log or another screen has the selection, nor
    // while the player has hidden the box.
    Handle selected = g_ui->selected();
    if (selected && g_ui->active_in_hierarchy(selected) && !(root && is_below(selected, root))) {
        blocked = "the selection is on " + g_ui->name(selected);
        return false;
    }
    if (box && k.gui_visible && !engine::unbox<bool>(invoke(k.gui_visible, box))) {
        blocked = "the dialogue box is hidden";
        return false;
    }
    return true;
}

void on_skip_update(Object *self) {
    SkipSeen &k = g_skip;
    if (!self || !k.go_next || il2cpp::il2cpp_object_get_class(self) != k.params) return;
    if (!g_runtime->global_enabled(kSkipSeen)) return;
    try {
        Object *line = field_object(self, k.current_line);
        bool typing = false, awaiting = false;
        il2cpp::il2cpp_field_get_value(self, k.typing, &typing);
        il2cpp::il2cpp_field_get_value(self, k.awaiting, &awaiting);
        if (line != k.line_object || (line && line_key_of(line) != k.key)) {
            // A new line: whether it was read is decided now, before it is shown.
            k.line_object = line;
            k.key = line ? line_key_of(line) : "";
            k.line_seen = k.seen.contains(k.key);
            k.no_skip = line && has_tag(line, k.no_skip_tag);
            k.saw_typing = k.marked = k.advanced = k.finished = false;
            k.waiting_frames = 0;
            if (line)
                g_log.write(Level::Debug, "skip_seen: line " + k.key + (k.line_seen ? " (read before)" : " (new)") +
                                              (k.no_skip ? " noskip" : ""));
        }
        if (!line) return;
        k.saw_typing = k.saw_typing || typing;
        // Read once the reveal has ended, or, for a line that is never revealed,
        // once it has waited for the player for a few frames (awaitConfirm is
        // already set while it is revealed).
        k.waiting_frames = awaiting && !typing ? k.waiting_frames + 1 : 0;
        if (!k.marked && !typing && (k.saw_typing || k.waiting_frames >= 10)) {
            k.marked = true;
            if (k.seen.add(k.key)) append_seen(k.key);
        }
        String *name = nullptr;
        il2cpp::il2cpp_field_get_value(self, k.box_name, &name);
        std::string box_name = engine::to_utf8(name);
        // The controller keeps pointing to its box after a scene change destroyed it.
        Object *box = field_object(self, k.current_box);
        if (box && !g_ui->alive(box)) box = nullptr;
        Handle root = box ? g_ui->game_object_of(box) : nullptr;
        bool skippable_box = box_name == k.dialogue_box || box_name == k.narrator_box;
        if (root && skippable_box && !k.button_failed.count(g_ui->instance_id(root))) {
            Handle buttons = g_ui->find(root, "Container/Buttons");
            if (buttons && !g_ui->find(buttons, "LTM Skip")) {
                // Outside the hook: the copy's Awake runs game code.
                il2cpp::GCHandle h = il2cpp::il2cpp_gchandle_new(static_cast<Object *>(root), false);
                g_deferred.push_back([h] {
                    Object *r = il2cpp::il2cpp_gchandle_get_target(h);
                    il2cpp::il2cpp_gchandle_free(h);
                    try {
                        if (r && g_ui->alive(r)) add_skip_button(r);
                    } catch (const std::exception &e) {
                        // The inputs still skip; only this box has no button.
                        try {
                            if (r && g_ui->alive(r)) g_skip.button_failed.insert(g_ui->instance_id(r));
                        } catch (...) {
                        }
                        g_log.write(Level::Warn, std::string("skip_seen: no skip button: ") + e.what());
                    }
                    g_ui->end_call();
                });
            } else if (buttons) {
                update_skip_icon(buttons);
            }
        }
        std::string blocked;
        skip::LineState st;
        st.held = skip_held(skippable_box ? root : nullptr, box, blocked);
        if (blocked != k.blocked) {
            k.blocked = blocked;
            if (!blocked.empty()) g_log.write(Level::Debug, "skip_seen: not skipping: " + blocked);
        }
        st.has_line = true;
        st.seen = k.line_seen;
        st.no_skip = k.no_skip;
        st.skippable_box = skippable_box;
        st.typing = typing;
        st.awaiting = awaiting;
        st.can_continue = field_object(self, k.next_dialogue) != nullptr;
        st.advanced = k.advanced;
        skip::Action action = skip::decide(st);
        if (action == skip::Action::FinishText) {
            Object *text = box ? field_object(box, k.display) : nullptr;
            if (!text || !g_ui->alive(text)) throw Mismatch("the dialogue box has no text");
            if (!k.finished) g_log.write(Level::Debug, "skip_seen: finishing the text of " + k.key);
            k.finished = true;
            invoke(k.skip_to_end, text);
        } else if (action == skip::Action::Advance) {
            k.advanced = true;
            g_log.write(Level::Debug, "skip_seen: skipped " + k.key);
            // As the game does for A: the line stops taking input and autoplay
            // stops (its pending wait would continue a second time), then GoNext.
            bool off = false;
            il2cpp::il2cpp_field_set_value(self, k.awaiting, &off);
            il2cpp::il2cpp_field_set_value(self, k.autoplay, &off);
            // Outside the hook: the next line starts from here.
            il2cpp::GCHandle h = il2cpp::il2cpp_gchandle_new(self, false);
            g_deferred.push_back([h] {
                Object *p = il2cpp::il2cpp_gchandle_get_target(h);
                il2cpp::il2cpp_gchandle_free(h);
                try {
                    if (p) invoke(g_skip.go_next, p);
                } catch (const std::exception &e) {
                    g_log.write(Level::Warn, std::string("skip_seen: could not continue: ") + e.what());
                }
            });
        }
        k.error.clear();
    } catch (const std::exception &e) {
        // A scene change can leave the controller pointing to objects being
        // destroyed: only this frame is skipped, the feature stays on.
        if (e.what() != k.error) {
            k.error = e.what();
            g_log.write(Level::Warn, std::string("skip_seen: skipped a frame: ") + e.what());
        }
    }
}

void install_skip_seen() {
    if (!g_runtime->global_enabled(kSkipSeen)) return;
    auto fail = [](const std::string &reason) { g_runtime->global_failed(kSkipSeen, reason); };
    SkipSeen &k = g_skip;
    k.params = engine::find_class("VisualNovel", "DialogueBoxParams");
    k.box = engine::find_class("VisualNovel", "DialogueBox");
    k.line = engine::find_class("Yarn.Unity", "LocalizedLine");
    k.stm = engine::find_class("", "SuperTextMesh");
    k.state = engine::find_class("VisualNovel", "GameStateHandler");
    k.button = engine::find_class("UnityEngine.UI", "Button");
    k.image = engine::find_class("UnityEngine.UI", "Image");
    k.sprite = engine::find_class("UnityEngine", "Sprite");
    k.toolbar_button = engine::find_class("VisualNovel", "ToolbarButton");
    k.input_glyph = engine::find_class("UIBase", "InputGlyph");
    k.mode = engine::find_class("UIBase", "ControllerModeHandler");
    k.resources = engine::find_class("UnityEngine", "Resources");
    if (k.button) {
        // Button.ButtonClickedEvent, a nested class: found through set_onClick's parameter.
        const MethodInfo *set = engine::find_method(k.button, "set_onClick", 1);
        if (set) k.click_event = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_method_get_param(set, 0));
    }
    if (!k.params || !k.box || !k.line || !k.stm || !k.button || !k.image || !k.sprite || !k.toolbar_button ||
        !k.input_glyph || !k.mode || !k.resources || !k.click_event)
        return fail("a game, Yarn or Unity class is missing");
    auto field = [](Class *c, const char *name) { return il2cpp::il2cpp_class_get_field_from_name(c, name); };
    k.current_line = field(k.params, "currentLine");
    k.typing = field(k.params, "isTyping");
    k.awaiting = field(k.params, "awaitConfirm");
    k.autoplay = field(k.params, "autoplay");
    k.next_dialogue = field(k.params, "nextDialogue");
    k.box_name = field(k.params, "currentDialogueBoxName");
    k.current_box = field(k.params, "currentDialogueBox");
    k.text_id = field(k.line, "TextID");
    k.metadata = field(k.line, "Metadata");
    k.display = field(k.box, "dialogueDisplay");
    k.glyph_empty = field(k.input_glyph, "empty");
    k.mode_instance = field(k.mode, "instance");
    k.mode_active = field(k.mode, "controllerActive");
    if (k.state) {
        k.state_instance = field(k.state, "instance");
        k.project = field(k.state, "yarnProjectName");
    }
    bool mode_ok = k.mode_active && (is_static(k.mode_active) || (k.mode_instance && is_static(k.mode_instance)));
    if (!k.current_line || !k.typing || !k.awaiting || !k.autoplay || !k.next_dialogue || !k.box_name || !k.current_box || !k.text_id || !k.metadata ||
        !k.display || !k.glyph_empty || !mode_ok)
        return fail("a field the feature reads is missing");
    k.go_next = engine::find_method(k.params, "GoNext", 0);
    k.skip_to_end = engine::find_method(k.stm, "SkipToEnd", 0);
    k.gui_visible = engine::find_method(k.box, "IsGUIVisible", 0);
    Class *selectable = engine::find_class("UnityEngine.UI", "Selectable");
    k.is_pressed = selectable ? engine::find_method(selectable, "IsPressed", 0) : nullptr;
    const MethodInfo *update = engine::find_method(k.params, "Update", 0);
    if (!k.go_next || !k.skip_to_end || !update || !returns_as_shaped(update, Shape::Instance0) ||
        !engine::find_method(k.resources, "FindObjectsOfTypeAll", 1, {"System.Type"}) ||
        !engine::find_method(k.image, "set_sprite", 1) || !engine::find_method(k.button, "set_onClick", 1))
        return fail("a method the feature calls is missing");
    if (!k.is_pressed) g_log.write(Level::Warn, "skip_seen: Selectable.IsPressed is missing; the skip button does not skip");
    try {
        k.no_skip_tag = static_string(k.params, "NO_SKIP_TAG");
        k.dialogue_box = static_string(k.params, "DIALOGUE_BOX");
        k.narrator_box = static_string(k.params, "NARRATOR_BOX");
    } catch (const std::exception &e) {
        return fail(e.what());
    }
    if (k.dialogue_box.empty() || k.narrator_box.empty()) return fail("the dialogue box names are empty");
    std::string text;
    if (GetFileAttributesW(k.file.c_str()) != INVALID_FILE_ATTRIBUTES && !read_file(k.file, text))
        g_log.write(Level::Warn, "skip_seen: seen_lines.txt could not be read");
    k.seen.load(text);
    std::string error;
    if (!hook(update, Shape::Instance0, true, on_skip_update, error)) return fail("DialogueBoxParams.Update: " + error);
    g_log.write(Level::Info, "skip_seen: " + std::to_string(k.seen.size()) + " read lines known; boxes '" + k.dialogue_box +
                                 "', '" + k.narrator_box + "', no-skip tag '" + k.no_skip_tag + "'");
    g_runtime->global_applied(kSkipSeen);
}

// --- psychological profile bar after Move and loading (FR-UI-56) ---------------------
// A game bug: in investigations the story shows a person's profile bar with the
// static Yarn command VisualNovel.ProgressBars.LoadPsychProfileBar(profile), in
// the dialogue on first arriving at a location. MoveLocationMenu.Travel destroys
// the bar (VisualNovel.VNProgressBar) without UnloadProgressBar, and on
// returning the story doesn't load it again, which can block progress. The
// tracker (core/psych) remembers the profile per location (the name of
// MoveLocationMenu.locations[index] moved to last); once the investigation
// choice has the focus after a return and no bar is shown, the same command
// runs again, as a coroutine of GameStateHandler. The story's own
// UnloadProgressBar, LoadInsightBar and LoadProgressBar clear the location;
// starting or loading a game (GameStateHandler.StartFreshYarnProject,
// LoadYarnProject) forgets everything.
//
// Saves have no place for this bar (GameState.ProgressBarType knows only None
// and Insight), so loading a save made while it was shown loses it too. A save's
// text passes through SaveHandler.SaveToSlot(slot, text) and, when it is loaded,
// CourtGameStateHandler.LoadState(text): saves made with the bar shown are
// recorded by the key of their text in psych_saves.txt (core/psych SavedBars);
// loading one restores the tracker to that location and bar, which is then shown
// again like after a return. The save files themselves are never touched.
//
// The game's commands are static, so their own detours are installed here
// rather than through hook().

struct PsychFix {
    psych::Tracker tracker;
    psych::SavedBars saves;
    std::wstring file;  // psych_saves.txt
    // The save loaded last and its frame: a reset by the load itself keeps it.
    psych::SavedBar loaded_save;
    uint64_t loaded_frame = 0;
    Class *bar = nullptr, *state = nullptr;
    il2cpp::FieldInfo *locations = nullptr, *state_instance = nullptr;
    const MethodInfo *load = nullptr, *start_coroutine = nullptr, *find_first = nullptr, *get_name = nullptr,
                     *display_name = nullptr;
    void *load_original = nullptr, *insight_original = nullptr, *progress_original = nullptr,
         *unload_original = nullptr, *load_state_original = nullptr;
    bool ready = false;
};
PsychFix g_psych;

// Runs a tracker update from a detour; no error reaches the game.
template <typename F>
void psych_note(F &&f) {
    if (!g_psych.ready || !g_runtime || !g_runtime->global_enabled(kPsychProfile)) return;
    try {
        f();
    } catch (const std::exception &e) {
        g_log.write(Level::Warn, std::string("psych_profile: ") + e.what());
    } catch (...) {
    }
}

// The name of the location `index` of a Move menu; "#index" without one.
std::string location_name(Object *menu, int32_t index) {
    std::vector<Object *> all = elements(field_object(menu, g_psych.locations));
    Object *bg = index >= 0 && static_cast<size_t>(index) < all.size() ? all[static_cast<size_t>(index)] : nullptr;
    std::string name;
    if (bg && engine::is_a(bg, g_classes->Object))
        name = engine::to_utf8(reinterpret_cast<String *>(invoke(g_psych.get_name, bg)));
    if (name.empty() && bg && g_psych.display_name)
        name = engine::to_utf8(reinterpret_cast<String *>(invoke(g_psych.display_name, bg)));
    return name.empty() ? "#" + std::to_string(index) : name;
}

bool bar_shown() { return invoke(g_psych.find_first, nullptr, {engine::type_object(g_psych.bar)}) != nullptr; }

std::string text_key(String *text) {
    return text ? psych::save_key(il2cpp::il2cpp_string_chars(text), static_cast<size_t>(il2cpp::il2cpp_string_length(text)))
                : "";
}

Object *psych_load(String *profile, const MethodInfo *mi) {
    psych_note([&] {
        g_psych.tracker.loaded(engine::to_utf8(profile));
        g_log.write(Level::Debug, "psych_profile: '" + engine::to_utf8(profile) + "' shown at '" +
                                      g_psych.tracker.location() + "'");
    });
    return reinterpret_cast<Object *(*)(String *, const MethodInfo *)>(g_psych.load_original)(profile, mi);
}

void psych_cleared(const char *what) {
    psych_note([&] {
        g_psych.tracker.cleared();
        g_log.write(Level::Debug, std::string("psych_profile: ") + what + " at '" + g_psych.tracker.location() + "'");
    });
}

Object *psych_insight(String *a, const MethodInfo *mi) {
    psych_cleared("insight bar");
    return reinterpret_cast<Object *(*)(String *, const MethodInfo *)>(g_psych.insight_original)(a, mi);
}

Object *psych_progress(String *a, String *b, const MethodInfo *mi) {
    psych_cleared("progress bar");
    return reinterpret_cast<Object *(*)(String *, String *, const MethodInfo *)>(g_psych.progress_original)(a, b, mi);
}

void psych_unload(const MethodInfo *mi) {
    psych_cleared("bar unloaded");
    reinterpret_cast<void (*)(const MethodInfo *)>(g_psych.unload_original)(mi);
}

void psych_travel(Object *self, int32_t index) {
    psych_note([&] {
        g_psych.tracker.travel(location_name(self, index));
        g_log.write(Level::Debug, "psych_profile: moving to '" + g_psych.tracker.location() + "'");
    });
}

void psych_reset() {
    psych_note([] {
        PsychFix &p = g_psych;
        // Loading a save resets the game state after LoadState: keep what it restored.
        if (!p.loaded_save.profile.empty() && g_frames - p.loaded_frame < 600) {
            p.tracker.restore(p.loaded_save.location, p.loaded_save.profile);
            g_log.write(Level::Debug, "psych_profile: game reset, the loaded save's bar is kept");
            return;
        }
        p.tracker.reset();
        g_log.write(Level::Debug, "psych_profile: game loaded, locations forgotten");
    });
}

// --- story detours, shared by FR-UI-51c and FR-UI-56 --------------------------------
// MinHook detours a method once, so travelling and loading or starting a game
// are noticed here and passed on to the features that want them.

struct StoryHooks {
    bool tried = false, travel = false;
    std::string travel_reason;  // why Travel isn't detoured
    void *travel_original = nullptr, *project_original = nullptr, *fresh_original = nullptr;
};
StoryHooks g_story;

// Travelling, loading or starting a game: the investigation choice starts
// from the game's default again (FR-UI-51c).
void forget_option(const char *why) {
    if (!selection_on()) return;
    g_inv.menu_return.forget();
    hold_before_menu(nullptr);
    if (g_inv.memory.remembered().empty()) return;
    g_inv.memory.forget();
    g_log.write(Level::Debug, std::string("investigation: ") + why + ", the choice's option is forgotten");
}

void story_travel(Object *self, int32_t index, const MethodInfo *mi) {
    forget_option("travelling");
    psych_travel(self, index);
    reinterpret_cast<void (*)(Object *, int32_t, const MethodInfo *)>(g_story.travel_original)(self, index, mi);
}

Object *story_project(Object *self, String *name, const MethodInfo *mi) {
    forget_option("game loaded");
    psych_reset();
    return reinterpret_cast<Object *(*)(Object *, String *, const MethodInfo *)>(g_story.project_original)(self, name, mi);
}

Object *story_fresh(Object *self, String *name, float fade, const MethodInfo *mi) {
    forget_option("game started");
    psych_note([] { g_psych.loaded_save = {}; });  // a new game: no save
    psych_reset();
    return reinterpret_cast<Object *(*)(Object *, String *, float, const MethodInfo *)>(g_story.fresh_original)(
        self, name, fade, mi);
}

bool detour(const MethodInfo *m, const char *where, const char *ret, void *replacement, void **original,
            std::string &reason);

// Installs the story detours once; whether Travel is detoured (else the reason).
// Loading and starting a game are optional (logged when missing).
bool install_story_hooks(std::string &travel_reason) {
    StoryHooks &k = g_story;
    if (!k.tried) {
        k.tried = true;
        Class *move = g_classes->comp[static_cast<int>(Comp::MoveLocationMenu)];
        Class *state = engine::find_class("VisualNovel", "GameStateHandler");
        std::string reason;
        k.travel = move && detour(engine::find_method(move, "Travel", 1, {"System.Int32"}), "MoveLocationMenu.Travel",
                                  "System.Void", reinterpret_cast<void *>(&story_travel), &k.travel_original, reason);
        if (!k.travel) k.travel_reason = move ? reason : "MoveLocationMenu not found";
        if (!state) {
            g_log.write(Level::Warn, "story: GameStateHandler not found; loading or starting a game isn't noticed");
        } else {
            if (!detour(engine::find_method(state, "LoadYarnProject", 1, {"System.String"}),
                        "GameStateHandler.LoadYarnProject", nullptr, reinterpret_cast<void *>(&story_project),
                        &k.project_original, reason))
                g_log.write(Level::Warn, "story: " + reason);
            if (!detour(engine::find_method(state, "StartFreshYarnProject", 2, {"System.String", "System.Single"}),
                        "GameStateHandler.StartFreshYarnProject", nullptr, reinterpret_cast<void *>(&story_fresh),
                        &k.fresh_original, reason))
                g_log.write(Level::Warn, "story: " + reason);
        }
    }
    travel_reason = k.travel_reason;
    return k.travel;
}

// A save is written: remembered when the bar is shown.
void psych_saving(int32_t slot, String *text) {
    psych_note([&] {
        PsychFix &p = g_psych;
        std::string profile = p.tracker.here();
        std::string key = text_key(text);
        bool shown = !profile.empty() && bar_shown();
        g_log.write(Level::Debug, "psych_profile: saving slot " + std::to_string(slot) + " (" + key + ")" +
                                      (shown ? " with the bar of '" + profile + "'" : ""));
        if (!shown) return;
        std::string line = p.saves.add(key, {profile, p.tracker.location()});
        if (line.empty()) return;
        FILE *f = _wfopen(p.file.c_str(), L"ab");
        bool ok = f && std::fwrite(line.data(), 1, line.size(), f) == line.size();
        if (f) ok = std::fclose(f) == 0 && ok;
        if (!ok) g_log.write(Level::Warn, "psych_profile: psych_saves.txt could not be written");
    });
}

// --- the SaveToSlot detour, shared by FR-UI-51e and FR-UI-56 -------------------------
// MinHook detours a method once: a written save is passed on from here.

struct SaveHook {
    bool tried = false, ok = false;
    std::string reason;  // why SaveToSlot isn't detoured
    void *original = nullptr;
};
SaveHook g_save_hook;

void save_written();

Object *save_to_slot(Object *self, int32_t slot, String *text, const MethodInfo *mi) {
    save_written();
    psych_saving(slot, text);
    return reinterpret_cast<Object *(*)(Object *, int32_t, String *, const MethodInfo *)>(g_save_hook.original)(
        self, slot, text, mi);
}

// Installs the SaveToSlot detour once; whether it is installed (else the reason).
bool install_save_hook(std::string &reason) {
    SaveHook &k = g_save_hook;
    if (!k.tried) {
        k.tried = true;
        Class *saver = engine::find_class("VisualNovel", "SaveHandler");
        if (!saver) k.reason = "SaveHandler not found";
        else k.ok = detour(engine::find_method(saver, "SaveToSlot", 2, {"System.Int32", "System.String"}),
                           "SaveHandler.SaveToSlot", nullptr, reinterpret_cast<void *>(&save_to_slot), &k.original,
                           k.reason);
    }
    reason = k.reason;
    return k.ok;
}

// --- back to the slot after saving (FR-UI-51e) ----------------------------------------
// After a save, the game selects the slot's Save button again once its popup
// closes. A save written (SaveToSlot) arms nav::SaveReturn; the frame tick then
// follows the selection: in a UIBase.GUIConfirm or none shown, it waits; on a
// button inside a SaveMenuButton other than the slot itself, the slot is
// selected as Cancel does, after the frame callback: SaveMenu.SetNavigationFocus(null)
// (the menu's focus is on the slots again, so the next Cancel closes it), then
// EventSystem.SetSelectedGameObject.
// Reported as save_return ([features] navigation).

struct SaveReturnFix {
    bool ready = false;
    Class *time = nullptr, *event_system = nullptr;
    const MethodInfo *navigation_focus = nullptr;  // SaveMenu.SetNavigationFocus(SaveMenuButton), optional
    int frame = -1;
    nav::SaveReturn state;
};
SaveReturnFix g_sr;

bool save_return_on() { return g_sr.ready && g_runtime && g_runtime->global_enabled(kSaveReturn); }

// From the SaveToSlot detour; no error reaches the game.
void save_written() {
    if (!save_return_on()) return;
    g_sr.state.saved();
    g_log.write(Level::Debug, "save_return: a save was written");
}

void save_return_frame() {
    if (!save_return_on() || !g_sr.state.armed()) return;
    try {
        int frame = engine::unbox<int32_t>(invoke(method(g_sr.time, "get_frameCount", 0), nullptr));
        if (frame == g_sr.frame) return;
        g_sr.frame = frame;
        using At = nav::SaveReturn::At;
        At at = At::Nothing;
        Object *slot = nullptr;
        Handle selected = g_ui->selected();
        if (selected && g_ui->active_in_hierarchy(selected)) {
            if (g_ui->enclosing(selected, Comp::GuiConfirm)) {
                at = At::Popup;
            } else if ((slot = g_ui->enclosing(selected, Comp::SaveMenuButton))) {
                Handle go = g_ui->game_object_of(slot);
                at = go && g_ui->instance_id(go) == g_ui->instance_id(selected) ? At::Slot : At::SlotButton;
            } else {
                at = At::Other;
            }
        }
        if (!g_sr.state.frame(at)) {
            if (!g_sr.state.armed())
                g_log.write(Level::Debug, "save_return: selection " + debug_path(selected) + ", nothing to do");
            return;
        }
        Handle go = g_ui->game_object_of(slot);
        g_log.write(Level::Debug, "save_return: selection " + debug_path(selected) + ", selecting the slot");
        il2cpp::GCHandle go_handle = il2cpp::il2cpp_gchandle_new(static_cast<Object *>(go), false);
        g_deferred.push_back([go_handle] {
            Object *target = il2cpp::il2cpp_gchandle_get_target(go_handle);
            il2cpp::il2cpp_gchandle_free(go_handle);
            if (!target || !g_ui->alive(target) || !g_ui->active_in_hierarchy(target)) return;
            try {
                Object *menu = g_sr.navigation_focus ? g_ui->enclosing(target, Comp::SaveMenu) : nullptr;
                if (menu) invoke(g_sr.navigation_focus, menu, {nullptr});
                Object *system = invoke(method(g_sr.event_system, "get_current", 0), nullptr);
                if (!system) return;
                invoke(method(g_sr.event_system, "SetSelectedGameObject", 1, {"UnityEngine.GameObject"}), system,
                       {target});
            } catch (const std::exception &e) {
                g_sr.ready = false;
                g_runtime->global_failed(kSaveReturn, e.what());
            }
        });
    } catch (const std::exception &e) {
        g_sr.ready = false;
        g_runtime->global_failed(kSaveReturn, e.what());
    }
}

void install_save_return() {
    if (!g_runtime->global_enabled(kSaveReturn)) return;
    auto fail = [](const std::string &reason) { g_runtime->global_failed(kSaveReturn, reason); };
    SaveReturnFix &r = g_sr;
    r.time = engine::find_class("UnityEngine", "Time");
    r.event_system = engine::find_class("UnityEngine.EventSystems", "EventSystem");
    Class *slot = g_classes->comp[static_cast<int>(Comp::SaveMenuButton)];
    if (!r.time || !r.event_system) return fail("a Unity class is missing");
    if (!slot || !g_classes->comp[static_cast<int>(Comp::GuiConfirm)]) return fail("a game class is missing");
    if (!engine::find_method(r.time, "get_frameCount", 0) || !engine::find_method(r.event_system, "get_current", 0) ||
        !engine::find_method(r.event_system, "SetSelectedGameObject", 1, {"UnityEngine.GameObject"}))
        return fail("a method the feature calls is missing");
    std::string reason;
    if (!install_save_hook(reason)) return fail(reason);
    Class *menu = g_classes->comp[static_cast<int>(Comp::SaveMenu)];
    if (menu) r.navigation_focus = engine::find_method(menu, "SetNavigationFocus", 1, {"VisualNovel.SaveMenuButton"});
    if (!r.navigation_focus)
        g_log.write(Level::Warn, "save_return: SaveMenu.SetNavigationFocus is missing; only selecting the slot");
    r.ready = true;
    g_runtime->global_applied(kSaveReturn);
}

// --- menus in colour during flashbacks (FR-UI-57) ------------------------------------
// A flashback greys the screen with a post-processing Volume (VNEffects, its
// flashBackEffect), which also greys the menus drawn over it. While a menu is
// open (PauseMenu, SaveMenu, SettingsMenu, TextLogGUI, ItemMenu; a GUIConfirm
// only while one of them was open the frame before) the volume is disabled
// (Behaviour.enabled, so the game's weight tween is left alone) and enabled
// again once they close. Reported as flashback_menus ([features] game_fixes).

struct FlashbackFix {
    bool ready = false;
    Class *effects = nullptr, *volume = nullptr, *time = nullptr, *confirm = nullptr;
    std::vector<Class *> menus;
    il2cpp::FieldInfo *instance = nullptr;  // VNEffects.instance (static), optional
    il2cpp::FieldInfo *flashback = nullptr;  // VNEffects.flashBackEffect
    il2cpp::FieldInfo *weight = nullptr;     // Volume.weight
    const MethodInfo *get_volume = nullptr;  // VNEffects.GetVolume(string), for a name
    bool by_name = false;                    // flashBackEffect is a string
    const MethodInfo *find_first = nullptr, *get_component = nullptr, *get_enabled = nullptr,
                     *set_enabled = nullptr, *active_and_enabled = nullptr;
    il2cpp::GCHandle owner = 0;     // the VNEffects object the volume belongs to
    il2cpp::GCHandle current = 0;   // its flashback volume
    il2cpp::GCHandle disabled = 0;  // the volume the mod disabled
    int frame = -1;
    uint64_t next_lookup = 0;
    bool was_open = false;
    std::string open_reason;
};
FlashbackFix g_fb;

Object *gc_target(il2cpp::GCHandle h) { return h ? il2cpp::il2cpp_gchandle_get_target(h) : nullptr; }

void gc_set(il2cpp::GCHandle &h, Object *o) {
    if (h) il2cpp::il2cpp_gchandle_free(h);
    h = o ? il2cpp::il2cpp_gchandle_new(o, false) : 0;
}

// `o` as a Volume: the object itself, a GameObject's Volume, or an
// EffectVolume's `effectVolume`.
Object *as_volume(Object *o, bool nested = false) {
    if (!o) return nullptr;
    if (engine::is_a(o, g_fb.volume)) return o;
    if (engine::is_a(o, g_classes->GameObject)) return invoke(g_fb.get_component, o, {engine::type_object(g_fb.volume)});
    if (nested) return nullptr;
    il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_field_from_name(il2cpp::il2cpp_object_get_class(o), "effectVolume");
    return f ? as_volume(field_object(o, f), true) : nullptr;
}

// The VNEffects object, or null; looked up again at most every 30 frames when gone.
Object *flashback_owner() {
    Object *fx = gc_target(g_fb.owner);
    if (fx && g_ui->alive(fx)) return fx;
    if (g_frames < g_fb.next_lookup) return nullptr;
    g_fb.next_lookup = g_frames + 30;
    fx = nullptr;
    if (g_fb.instance) il2cpp::il2cpp_field_static_get_value(g_fb.instance, &fx);
    if (!fx || !g_ui->alive(fx)) fx = invoke(g_fb.find_first, nullptr, {engine::type_object(g_fb.effects)});
    gc_set(g_fb.owner, fx);
    gc_set(g_fb.current, nullptr);
    if (!fx) return nullptr;
    Object *volume = nullptr;
    if (g_fb.by_name) {
        String *name = reinterpret_cast<String *>(field_object(fx, g_fb.flashback));
        if (name) {
            uint32_t iflags = 0;
            bool stat = (il2cpp::il2cpp_method_get_flags(g_fb.get_volume, &iflags) & 0x10) != 0;
            volume = as_volume(invoke(g_fb.get_volume, stat ? nullptr : fx, {name}));
        }
        g_log.write(Level::Debug, "flashback_menus: flashback effect '" + engine::to_utf8(name) + "', volume " +
                                      (volume ? "found" : "missing"));
    } else {
        volume = as_volume(field_object(fx, g_fb.flashback));
        g_log.write(Level::Debug, std::string("flashback_menus: flashback volume ") + (volume ? "found" : "missing"));
    }
    gc_set(g_fb.current, volume);
    return fx;
}

// The menu class with an active instance, or empty.
std::string open_menu() {
    for (Class *k : g_fb.menus)
        if (invoke(g_fb.find_first, nullptr, {engine::type_object(k)})) return il2cpp::il2cpp_class_get_name(k);
    if (g_fb.was_open && g_fb.confirm && invoke(g_fb.find_first, nullptr, {engine::type_object(g_fb.confirm)}))
        return il2cpp::il2cpp_class_get_name(g_fb.confirm);
    return {};
}

void set_volume_enabled(Object *volume, bool on) {
    invoke(g_fb.set_enabled, volume, {&on});
}

// Enables the volume the mod disabled again, if it still exists.
void restore_flashback(const char *why) {
    Object *held = gc_target(g_fb.disabled);
    gc_set(g_fb.disabled, nullptr);
    if (!held || !g_ui->alive(held)) return;
    set_volume_enabled(held, true);
    g_log.write(Level::Debug, std::string("flashback_menus: greyscale back on (") + why + ")");
}

void flashback_frame() {
    if (!g_fb.ready || !g_runtime->global_enabled(kFlashbackMenus)) return;
    try {
        int frame = engine::unbox<int32_t>(invoke(method(g_fb.time, "get_frameCount", 0), nullptr));
        if (frame == g_fb.frame) return;
        g_fb.frame = frame;
        flashback_owner();
        Object *volume = gc_target(g_fb.current);
        if (volume && !g_ui->alive(volume)) volume = nullptr;
        Object *held = gc_target(g_fb.disabled);
        if (held && held != volume) {
            restore_flashback("the effect changed");
            held = nullptr;
        }
        bool greyed = false;
        if (volume && !held && engine::unbox<bool>(invoke(g_fb.active_and_enabled, volume))) {
            float weight = 0.0f;
            il2cpp::il2cpp_field_get_value(volume, g_fb.weight, &weight);
            greyed = weight > 0.0f;
        }
        if (!greyed && !held) {
            g_fb.was_open = false;
            return;
        }
        std::string menu = open_menu();
        g_fb.was_open = !menu.empty();
        if (menu.empty()) {
            g_fb.open_reason.clear();
            restore_flashback("menus closed");
            return;
        }
        if (menu != g_fb.open_reason) g_log.write(Level::Debug, "flashback_menus: menu open: " + menu);
        g_fb.open_reason = menu;
        // The game may enable it again itself while a menu is open.
        if (engine::unbox<bool>(invoke(g_fb.get_enabled, volume))) {
            set_volume_enabled(volume, false);
            if (!held) g_log.write(Level::Debug, "flashback_menus: greyscale off while " + menu + " is open");
        }
        gc_set(g_fb.disabled, volume);
    } catch (const std::exception &e) {
        g_fb.ready = false;
        try {
            restore_flashback("stopping");
        } catch (...) {
        }
        g_runtime->global_failed(kFlashbackMenus, e.what());
    }
}

void install_flashback_menus() {
    if (!g_runtime->global_enabled(kFlashbackMenus)) return;
    auto fail = [](const std::string &reason) { g_runtime->global_failed(kFlashbackMenus, reason); };
    FlashbackFix &f = g_fb;
    f.effects = engine::find_class("VisualNovel", "VNEffects");
    if (!f.effects) f.effects = engine::find_class_any("VNEffects");
    f.volume = engine::find_class("UnityEngine.Rendering", "Volume");
    f.time = engine::find_class("UnityEngine", "Time");
    Class *behaviour = engine::find_class("UnityEngine", "Behaviour");
    Class *pause = engine::find_class("VisualNovel", "PauseMenu");
    if (!pause) pause = engine::find_class_any("PauseMenu");
    if (!f.effects || !f.volume || !f.time || !behaviour) return fail("a game or Unity class is missing");
    if (!pause) return fail("PauseMenu not found");
    f.menus = {pause};
    for (Comp c : {Comp::SaveMenu, Comp::SettingsMenu, Comp::TextLogGUI, Comp::ItemMenu})
        if (Class *k = g_classes->comp[static_cast<int>(c)]) f.menus.push_back(k);
        else g_log.write(Level::Warn, std::string("flashback_menus: ") + comp_name(c) + " not found; it stays grey");
    f.confirm = g_classes->comp[static_cast<int>(Comp::GuiConfirm)];
    f.flashback = il2cpp::il2cpp_class_get_field_from_name(f.effects, "flashBackEffect");
    f.weight = il2cpp::il2cpp_class_get_field_from_name(f.volume, "weight");
    il2cpp::FieldInfo *instance = il2cpp::il2cpp_class_get_field_from_name(f.effects, "instance");
    f.instance = instance && is_static(instance) ? instance : nullptr;
    if (!f.flashback || is_static(f.flashback) || !f.weight) return fail("a field the fix reads is missing");
    char *t = il2cpp::il2cpp_type_get_name(il2cpp::il2cpp_field_get_type(f.flashback));
    std::string type = t ? t : "";
    if (t) il2cpp::il2cpp_free(t);
    g_log.write(Level::Debug, "flashback_menus: VNEffects.flashBackEffect is " + type);
    Class *field_class = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(f.flashback));
    f.by_name = type == "System.String";
    if (f.by_name) {
        f.get_volume = engine::find_method(f.effects, "GetVolume", 1, {"System.String"});
        if (!f.get_volume) return fail("VNEffects.GetVolume(string) not found");
    } else if (!field_class || il2cpp::il2cpp_class_is_valuetype(field_class)) {
        return fail("VNEffects.flashBackEffect is " + type);
    }
    f.find_first = engine::find_method(g_classes->Object, "FindFirstObjectByType", 1, {"System.Type"});
    f.get_component = engine::find_method(g_classes->GameObject, "GetComponent", 1, {"System.Type"});
    f.get_enabled = engine::find_method(behaviour, "get_enabled", 0);
    f.set_enabled = engine::find_method(behaviour, "set_enabled", 1, {"System.Boolean"});
    f.active_and_enabled = engine::find_method(behaviour, "get_isActiveAndEnabled", 0);
    if (!f.find_first || !f.get_component || !f.get_enabled || !f.set_enabled || !f.active_and_enabled ||
        !engine::find_method(f.time, "get_frameCount", 0))
        return fail("a method the fix calls is missing");
    f.ready = true;
    g_runtime->global_applied(kFlashbackMenus);
}

// --- the Hide GUI input shows the GUI again (FR-UI-51f) ------------------------------
// DialogueToolbar.Update hides the dialogue box when Rewired's
// GetButtonDown(DialogueToolbar.HIDE_GUI) is true (R3): alpha 0, not
// interactable, and a flag that holds the dialogue back. DialogueBox.Update
// shows it again on GetAnyButtonDown while it is hidden (A, a click): alpha 1,
// and it clears that flag. R3 is a button too, so a second press does show it,
// but the toolbar hides it again in the same frame. While the current box
// (DialogueBoxParams.currentDialogueBox) was hidden when the frame began, the
// mod answers false to the toolbar's query, so R3 does what A does. The state
// is read by the frame tick, after the game's updates; the DialogueBoxParams
// object is taken from its Update. Reported as gui_toggle ([features] navigation).

struct GuiToggleFix {
    bool ready = false;
    Class *time = nullptr, *params = nullptr;
    il2cpp::FieldInfo *current_box = nullptr;
    const MethodInfo *visible = nullptr;
    std::string action;  // the Rewired action
    il2cpp::GCHandle params_obj = 0;
    int hidden_frame = -1;  // the last frame at whose end the box was hidden
    int logged_frame = -1;  // the last frame a press was let through to show it
    std::string error;      // the last frame skipped, logged once
};
GuiToggleFix g_gt;

bool gui_toggle_on() { return g_gt.ready && g_runtime && g_runtime->global_enabled(kGuiToggle); }

int frame_count(Class *time) { return engine::unbox<int32_t>(invoke(method(time, "get_frameCount", 0), nullptr)); }

void on_gui_toggle_update(Object *self) {
    if (!self || !gui_toggle_on() || il2cpp::il2cpp_object_get_class(self) != g_gt.params) return;
    if (gc_target(g_gt.params_obj) != self) gc_set(g_gt.params_obj, self);
}

void gui_toggle_frame() {
    GuiToggleFix &t = g_gt;
    if (!gui_toggle_on()) return;
    try {
        Object *params = gc_target(t.params_obj);
        Object *box = params ? field_object(params, t.current_box) : nullptr;
        if (!box || !g_ui->alive(box) || engine::unbox<bool>(invoke(t.visible, box))) return;
        t.hidden_frame = frame_count(t.time);
        t.error.clear();
    } catch (const std::exception &e) {
        // A scene change can leave the box being destroyed: only this frame
        // is skipped, the feature stays on.
        if (e.what() != t.error) {
            t.error = e.what();
            g_log.write(Level::Warn, std::string("gui_toggle: skipped a frame: ") + e.what());
        }
    }
}

// The toolbar's Hide GUI query: not while the box is hidden since the last frame.
bool filter_hide_gui(Object *, String *action, bool result, BoolOriginal, const MethodInfo *) {
    GuiToggleFix &t = g_gt;
    if (!result || t.hidden_frame < 0 || !gui_toggle_on() || !equals(action, t.action.c_str())) return result;
    int frame = frame_count(t.time);
    if (frame != t.hidden_frame + 1) return result;
    if (frame != t.logged_frame) {
        t.logged_frame = frame;
        g_log.write(Level::Debug, "gui_toggle: the GUI is hidden; the press shows it as any button does");
    }
    return false;
}

void install_gui_toggle() {
    if (!g_runtime->global_enabled(kGuiToggle)) return;
    auto fail = [](const std::string &reason) { g_runtime->global_failed(kGuiToggle, reason); };
    GuiToggleFix &t = g_gt;
    t.time = engine::find_class("UnityEngine", "Time");
    t.params = engine::find_class("VisualNovel", "DialogueBoxParams");
    Class *box = engine::find_class("VisualNovel", "DialogueBox");
    Class *toolbar = engine::find_class("VisualNovel", "DialogueToolbar");
    Class *player = engine::find_class("Rewired", "Player");
    if (!t.time || !t.params || !box || !toolbar || !player) return fail("a game, Rewired or Unity class is missing");
    t.current_box = il2cpp::il2cpp_class_get_field_from_name(t.params, "currentDialogueBox");
    if (!t.current_box || is_static(t.current_box)) return fail("DialogueBoxParams.currentDialogueBox is missing");
    std::string action;
    try {
        action = static_string(toolbar, "HIDE_GUI");
    } catch (const std::exception &) {
        return fail("DialogueToolbar.HIDE_GUI not found");
    }
    if (action.empty()) return fail("DialogueToolbar.HIDE_GUI is empty");
    t.visible = engine::find_method(box, "IsGUIVisible", 0);
    const MethodInfo *update = engine::find_method(t.params, "Update", 0);
    const MethodInfo *button_down = engine::find_method(player, "GetButtonDown", 1, {"System.String"});
    if (!t.visible || !update || !returns_as_shaped(update, Shape::Instance0) || !button_down ||
        !engine::find_method(t.time, "get_frameCount", 0))
        return fail("a method the feature calls is missing");
    if (!returns_as_shaped(button_down, Shape::InstanceStrRetBool))
        return fail("Player.GetButtonDown has an unexpected return type");
    t.action = action;
    std::string error;
    if (!hook(update, Shape::Instance0, false, on_gui_toggle_update, error)) return fail("DialogueBoxParams.Update: " + error);
    if (!hook(button_down, Shape::InstanceStrRetBool, false, nullptr, error, nullptr, nullptr, filter_hide_gui))
        return fail("Player.GetButtonDown: " + error);
    t.ready = true;
    g_log.write(Level::Info, "gui_toggle: action '" + action + "'");
    g_runtime->global_applied(kGuiToggle);
}

// A save is loaded: its bar, if it was made with one, comes back.
Object *psych_load_state(Object *self, String *text, const MethodInfo *mi) {
    psych_note([&] {
        PsychFix &p = g_psych;
        std::string key = text_key(text);
        const psych::SavedBar *bar = p.saves.find(key);
        g_log.write(Level::Debug, "psych_profile: loading a save (" + key + ")");
        p.loaded_save = bar ? *bar : psych::SavedBar{};
        p.loaded_frame = g_frames;
        if (!bar) {
            p.tracker.reset();
            return;
        }
        p.tracker.restore(bar->location, bar->profile);
        g_log.write(Level::Info, "psych_profile: the save was made with the profile bar of '" + bar->profile +
                                     "' at '" + bar->location + "'");
    });
    return reinterpret_cast<Object *(*)(Object *, String *, const MethodInfo *)>(g_psych.load_state_original)(self, text,
                                                                                                             mi);
}

// Once per arrival or load: the remembered bar, when the investigation choice
// has the focus (any arrival dialogue is over) and no bar is shown.
void psych_frame() {
    if (!g_psych.ready || !g_psych.tracker.pending() || !g_runtime->global_enabled(kPsychProfile)) return;
    try {
        Handle selected = g_ui->selected();
        if (!selected || !g_ui->active_in_hierarchy(selected) || !g_ui->enclosing(selected, Comp::OptionButtonList))
            return;
        std::string location = g_psych.tracker.location();
        std::string profile = g_psych.tracker.check(bar_shown());
        if (profile.empty()) return;
        Object *state = nullptr;
        il2cpp::il2cpp_field_static_get_value(g_psych.state_instance, &state);
        if (!state || !g_ui->alive(state)) throw Mismatch("no GameStateHandler to run the bar on");
        g_log.write(Level::Info, "psych_profile: the profile bar of '" + profile + "' at '" + location +
                                     "' is missing; showing it again");
        il2cpp::GCHandle h = il2cpp::il2cpp_gchandle_new(state, false);
        // Outside the hook: the command runs game code (and the load detour).
        g_deferred.push_back([h, profile] {
            Object *host = il2cpp::il2cpp_gchandle_get_target(h);
            il2cpp::il2cpp_gchandle_free(h);
            if (!host) return;
            try {
                Object *routine = invoke(g_psych.load, nullptr, {engine::to_string(profile)});
                if (!routine) throw Mismatch("LoadPsychProfileBar returned no coroutine");
                invoke(g_psych.start_coroutine, host, {routine});
            } catch (const std::exception &e) {
                g_runtime->global_failed(kPsychProfile, std::string("could not show the bar again: ") + e.what());
            }
        });
    } catch (const std::exception &e) {
        g_runtime->global_failed(kPsychProfile, e.what());
    }
}

// The return type's name of `m`.
std::string return_type(const MethodInfo *m) {
    char *n = il2cpp::il2cpp_type_get_name(il2cpp::il2cpp_method_get_return_type(m));
    std::string s = n ? n : "";
    if (n) il2cpp::il2cpp_free(n);
    return s;
}

// Whether a detour returning a pointer passes the result of `m` through
// unchanged: results in the integer register (void, bool, int, references),
// not floats or structs.
bool in_integer_register(const MethodInfo *m) {
    std::string ret = return_type(m);
    if (ret == "System.Void" || ret == "System.Boolean" || ret == "System.Int32") return true;
    Class *k = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_method_get_return_type(m));
    return k && !il2cpp::il2cpp_class_is_valuetype(k);
}

// Installs a detour on `m` (returning `ret`, or with `ret` null any result
// passed in the integer register); false (with the reason) otherwise.
bool detour(const MethodInfo *m, const char *where, const char *ret, void *replacement, void **original,
            std::string &reason) {
    if (!m) {
        reason = std::string(where) + " not found";
        return false;
    }
    if (ret ? return_type(m) != ret : !in_integer_register(m)) {
        reason = std::string(where) + " returns " + return_type(m);
        return false;
    }
    void *target = engine::method_pointer(m);
    for (int i = 0; target && i < g_slot_count; ++i) {
        if (g_slots[i].target == target) {
            reason = std::string(where) + " shares its code with a hooked method";
            return false;
        }
    }
    MH_STATUS st = target ? MH_CreateHook(target, replacement, original) : MH_ERROR_NOT_EXECUTABLE;
    if (st == MH_OK) st = MH_EnableHook(target);
    if (st != MH_OK) {
        reason = std::string(where) + ": MinHook: " + MH_StatusToString(st);
        return false;
    }
    return true;
}

void install_psych_profile() {
    if (!g_runtime->global_enabled(kPsychProfile)) return;
    auto fail = [](const std::string &reason) { g_runtime->global_failed(kPsychProfile, reason); };
    PsychFix &p = g_psych;
    Class *bars = engine::find_class("VisualNovel", "ProgressBars");
    Class *move = g_classes->comp[static_cast<int>(Comp::MoveLocationMenu)];
    Class *behaviour = engine::find_class("UnityEngine", "MonoBehaviour");
    p.bar = engine::find_class("VisualNovel", "VNProgressBar");
    p.state = engine::find_class("VisualNovel", "GameStateHandler");
    Class *background = engine::find_class("VisualNovel", "Background");
    if (!bars || !move || !behaviour || !p.bar || !p.state || !background || !g_classes->comp[static_cast<int>(Comp::OptionButtonList)])
        return fail("a game or Unity class is missing");
    p.locations = il2cpp::il2cpp_class_get_field_from_name(move, "locations");
    p.state_instance = il2cpp::il2cpp_class_get_field_from_name(p.state, "instance");
    if (!p.locations || !p.state_instance || !is_static(p.state_instance)) return fail("a field the fix reads is missing");
    p.load = engine::find_method(bars, "LoadPsychProfileBar", 1, {"System.String"});
    p.start_coroutine = engine::find_method(behaviour, "StartCoroutine", 1, {"System.Collections.IEnumerator"});
    p.find_first = engine::find_method(g_classes->Object, "FindFirstObjectByType", 1, {"System.Type"});
    p.get_name = engine::find_method(g_classes->Object, "get_name", 0);
    p.display_name = engine::find_method(background, "GetDisplayName", 0);
    if (!p.load || !p.start_coroutine || !p.find_first || !p.get_name) return fail("a method the fix calls is missing");
    const char *enumerator = "System.Collections.IEnumerator";
    std::string reason;
    bool ok = detour(p.load, "ProgressBars.LoadPsychProfileBar", enumerator, reinterpret_cast<void *>(&psych_load),
                     &p.load_original, reason) &&
              detour(engine::find_method(bars, "LoadInsightBar", 1, {"System.String"}), "ProgressBars.LoadInsightBar",
                     enumerator, reinterpret_cast<void *>(&psych_insight), &p.insight_original, reason) &&
              detour(engine::find_method(bars, "LoadProgressBar", 2, {"System.String", "System.String"}),
                     "ProgressBars.LoadProgressBar", enumerator, reinterpret_cast<void *>(&psych_progress),
                     &p.progress_original, reason) &&
              detour(engine::find_method(bars, "UnloadProgressBar", 0), "ProgressBars.UnloadProgressBar", "System.Void",
                     reinterpret_cast<void *>(&psych_unload), &p.unload_original, reason) &&
              install_story_hooks(reason);
    if (!ok) {
        // Detours installed so far stay harmless: the tracker is never ready.
        return fail(reason);
    }
    // Starting or loading a game forgets the locations (install_story_hooks);
    // without those detours, a location keeps its bar for the rest of the
    // session (logged, the fix stays on).
    // Saves made with the bar shown (logged when unavailable: then only Move is fixed).
    std::string text;
    if (GetFileAttributesW(p.file.c_str()) != INVALID_FILE_ATTRIBUTES && !read_file(p.file, text))
        g_log.write(Level::Warn, "psych_profile: psych_saves.txt could not be read");
    p.saves.load(text);
    Class *court = engine::find_class("Courtroom", "CourtGameStateHandler");
    bool saves = court && install_save_hook(reason) &&
                 detour(engine::find_method(court, "LoadState", 1, {"System.String"}),
                        "CourtGameStateHandler.LoadState", nullptr, reinterpret_cast<void *>(&psych_load_state),
                        &p.load_state_original, reason);
    if (!saves) g_log.write(Level::Warn, "psych_profile: saves keep no bar: " + (court ? reason : std::string("a save class is missing")));
    else g_log.write(Level::Debug, "psych_profile: " + std::to_string(p.saves.size()) + " saves with a bar known");
    p.ready = true;
    g_runtime->global_applied(kPsychProfile);
}

// `all` = false: only the settings tab (master switch off).
void install(bool all) {
    g_classes = std::make_unique<engine::UnityClasses>();
    std::vector<std::string> missing = g_classes->resolve();
    for (const std::string &m : missing) g_log.write(Level::Warn, "class not found: " + m);
    if (!g_classes->GameObject || !g_classes->Component || !g_classes->Transform || !g_classes->RectTransform ||
        !g_classes->Object) {
        g_log.write(Level::Error, "core Unity classes are missing; the mod stays inactive");
        for (const char *k : kFeatureKeys) g_log.write(Level::Error, std::string("FEATURE ") + k + " failed: Unity classes missing");
        return;
    }
    g_ui = std::make_unique<engine::UnityUi>(*g_classes);

    MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        g_log.write(Level::Error, std::string("MinHook initialisation failed: ") + MH_StatusToString(init));
        return;
    }

    bool hooked[kTargetCount] = {};
    std::string reasons[kTargetCount];
    for (const HookSpec &h : kHooks) {
        if (!all && h.target != Target::SettingsMenu) continue;
        int t = static_cast<int>(h.target);
        Class *k = engine::find_class(h.ns, h.cls);
        const MethodInfo *m = k ? engine::find_method(k, h.name, h.argc) : nullptr;
        std::string where = std::string(h.cls) + "." + h.name;
        if (!m) {
            reasons[t] = where + " not found";
            g_log.write(Level::Warn, "hook " + where + ": not found");
            continue;
        }
        if (!returns_as_shaped(m, h.shape)) {
            reasons[t] = where + " has an unexpected return type";
            g_log.write(Level::Warn, "hook " + where + ": unexpected return type");
            continue;
        }
        std::string error;
        if (hook(m, h.shape, h.prefix, announce(h.target), error)) {
            hooked[t] = true;
            g_log.write(Level::Debug, "hooked " + where);
        } else {
            reasons[t] = where + ": " + error;
            g_log.write(Level::Warn, "hook " + where + ": " + error);
        }
    }
    {
        Class *menu = engine::find_class("UIBase", "SettingsMenu");
        const MethodInfo *awake = menu ? engine::find_method(menu, "Awake", 0) : nullptr;
        std::string error;
        if (!awake || !hook(awake, Shape::Instance0, true, forget_missing_last_tab, error))
            g_log.write(Level::Warn, "settings menu last-tab guard unavailable: " + (awake ? error : "Awake not found"));
    }
    std::string skip_reason;
    if (hooked[static_cast<int>(Target::SettingsMenu)] && !install_skips(skip_reason)) {
        // Without the skips the game would store the mod's values in its own settings.
        hooked[static_cast<int>(Target::SettingsMenu)] = false;
        reasons[static_cast<int>(Target::SettingsMenu)] = skip_reason;
        g_log.write(Level::Warn, "settings tab: " + skip_reason);
    }
    if (all) install_navigation();
    if (all) install_investigation();
    if (all) install_evidence_buttons();
    if (all) install_right_stick();
    if (all) install_save_return();
    if (all) install_autoplay_delay();
    if (all) install_skip_seen();
    if (all) install_psych_profile();
    if (all) install_flashback_menus();
    if (all) install_gui_toggle();
    for (int t = 0; t < kTargetCount; ++t) {
        if (!hooked[t]) g_runtime->target_unavailable(static_cast<Target>(t), "no hook point: " + reasons[t]);
    }

    // Per-frame tick, right before the canvases are laid out and drawn.
    Class *canvas = engine::find_class("UnityEngine", "Canvas");
    const MethodInfo *frame = canvas ? engine::find_method(canvas, "SendWillRenderCanvases", 0) : nullptr;
    std::string error = "Canvas.SendWillRenderCanvases not found";
    if (!frame || !hook(frame, Shape::Static0, true, on_frame, error)) {
        g_log.write(Level::Error, "frame hook unavailable: " + error);
        g_runtime->target_unavailable(Target::ItemMenu, "frame hook unavailable");
        g_runtime->target_unavailable(Target::Notification, "frame hook unavailable");
        g_runtime->target_unavailable(Target::SettingsMenu, "frame hook unavailable");
        g_runtime->target_unavailable(Target::SaveMenu, "frame hook unavailable");
        g_runtime->global_failed("pause_when_unfocused", "frame hook unavailable");
        g_runtime->global_failed(kSelectionBorder, "frame hook unavailable");
    }
}

uintptr_t g_game_assembly = 0;  // base address of GameAssembly.dll

// Writes a class's fields and methods (with their offsets in GameAssembly.dll)
// to the log, labelled `item`.
void dump_class(Class *k, const std::string &item, Level level) {
    void *it = nullptr;
    while (il2cpp::FieldInfo *f = il2cpp::il2cpp_class_get_fields(k, &it)) {
        char *t = il2cpp::il2cpp_type_get_name(il2cpp::il2cpp_field_get_type(f));
        char off[24];
        std::snprintf(off, sizeof(off), " @0x%zx", il2cpp::il2cpp_field_get_offset(f));
        g_log.write(level, "dump " + item + " field " + il2cpp::il2cpp_field_get_name(f) + " : " + (t ? t : "?") + off);
        if (t) il2cpp::il2cpp_free(t);
    }
    it = nullptr;
    while (const MethodInfo *m = il2cpp::il2cpp_class_get_methods(k, &it)) {
        std::string sig;
        for (uint32_t i = 0; i < il2cpp::il2cpp_method_get_param_count(m); ++i) {
            char *t = il2cpp::il2cpp_type_get_name(il2cpp::il2cpp_method_get_param(m, i));
            sig += (i ? ", " : "") + std::string(t ? t : "?");
            if (t) il2cpp::il2cpp_free(t);
        }
        uint32_t iflags = 0;
        bool is_static = (il2cpp::il2cpp_method_get_flags(m, &iflags) & 0x10) != 0;
        // The code's offset in GameAssembly.dll, for reading it with a disassembler.
        char rva[32] = "";
        if (void *code = engine::method_pointer(m))
            std::snprintf(rva, sizeof(rva), " rva=0x%llx",
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(code) - g_game_assembly));
        g_log.write(level, "dump " + item + " method " + (is_static ? "static " : "") +
                                     il2cpp::il2cpp_method_get_name(m) + "(" + sig + ")" + rva);
    }
}

// Maintainer aid: `[debug] dump_classes = Namespace.Class, ...` in config.ini
// writes those classes' fields and methods to the log at start-up.
void dump_classes(const std::string &config_text) {
    std::string section, list;
    std::istringstream in(config_text);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line[0] == '[') section = line;
        else if (section == "[debug]" && line.rfind("dump_classes", 0) == 0 && line.find('=') != std::string::npos)
            list = line.substr(line.find('=') + 1);
    }
    std::istringstream items(list);
    for (std::string item; std::getline(items, item, ',');) {
        item.erase(0, item.find_first_not_of(' '));
        item.erase(item.find_last_not_of(' ') + 1);
        if (item.empty()) continue;
        size_t dot = item.rfind('.');
        std::string ns = dot == std::string::npos ? "" : item.substr(0, dot);
        std::string name = dot == std::string::npos ? item : item.substr(dot + 1);
        Class *k = engine::find_class(ns.c_str(), name.c_str());
        if (!k) {
            g_log.write(Level::Info, "dump " + item + ": not found");
            continue;
        }
        dump_class(k, item, Level::Info);
    }
}

}  // namespace

void runtime_start(void *self_module, void *game_assembly) {
    wchar_t path[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(static_cast<HMODULE>(self_module), path, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2) return;
    std::wstring dir(path, n);
    dir = dir.substr(0, dir.find_last_of(L"\\/"));
    std::wstring mod_dir = dir + L"\\TyrionCuthbertImprovementsMod";
    DWORD attrs = GetFileAttributesW(mod_dir.c_str());
    // Without its folder the mod is not installed: stay completely inactive.
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return;

    g_log.open(mod_dir + L"\\runtime.log");
    g_log.write(Level::Info, std::string("Tyrion Cuthbert Larger Text Mod ") + LTM_VERSION);
    wchar_t exe[MAX_PATH * 2];
    DWORD exe_len = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    g_log.write(Level::Info, "game: " + narrow(std::wstring(exe, exe_len)));

    std::string text;
    ConfigResult config;
    if (read_file(mod_dir + L"\\config.ini", text)) {
        config = parse_config(text);
    } else {
        config = parse_config("");
        config.warnings.assign(1, "config.ini not found; using the defaults");
    }
    for (const std::string &w : config.warnings) g_log.write(Level::Warn, "config: " + w);
    const Settings &s = config.settings;
    g_log.set_debug(s.debug);
    {
        std::ostringstream line;
        line << "settings: enabled=" << (s.enabled ? "true" : "false") << " scale=" << s.scale
             << " opacity=" << s.opacity << " autoplay_delay=" << s.autoplay_delay;
        for (const char *k : kFeatureKeys) line << " " << k << "=" << (s.feature(k) ? "on" : "off");
        g_log.write(Level::Info, line.str());
    }

    if (const char *missing = il2cpp::resolve(game_assembly)) {
        g_log.write(Level::Error, std::string("IL2CPP export missing: ") + missing + "; the mod stays inactive");
        return;
    }

    g_game_assembly = reinterpret_cast<uintptr_t>(game_assembly);
    dump_classes(text);
    g_command_file = mod_dir + L"\\debug-commands.txt";
    g_commands = debug_commands_enabled(text);
    if (g_commands) g_log.write(Level::Warn, "debug command file enabled");
    g_runtime = std::make_unique<Runtime>(s, g_log);
    g_store = std::make_unique<FileStore>(mod_dir + L"\\config.ini");
    g_skip.file = mod_dir + L"\\seen_lines.txt";
    g_psych.file = mod_dir + L"\\psych_saves.txt";
    g_runtime->set_config_store(g_store.get());
    if (!s.enabled) {
        // FR-RT-10: only the Mod tab in the Settings menu, so the mod can be
        // switched back on in the game.
        g_log.write(Level::Info, "master switch is off: the mod changes nothing but adds its settings tab");
    }
    g_runtime->report_disabled();
    try {
        install(s.enabled);
    } catch (const std::exception &e) {
        g_log.write(Level::Error, std::string("start-up failed: ") + e.what());
        g_runtime.reset();
    } catch (...) {
        g_log.write(Level::Error, "start-up failed");
        g_runtime.reset();
    }
}

}  // namespace ltm
