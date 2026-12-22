// SPDX-License-Identifier: GPL-3.0-or-later

// wallpaperx-scene-scripts: the process one scene's scripts run in (script_protocol.h). Started by
// SceneScripts, never by hand.

#include "../../../shared/ascii_case.h"
#include "../../../shared/display_text.h"
#include "../../../shared/we_numbers.h"
#include "daemon/we_compat/confinement.h"
#include "daemon/we_compat/playback.h"
#include "script_library.h"
#include "script_protocol.h"

#include <quickjs.h>

#include <fcntl.h>
#include <langinfo.h>
#include <locale.h>
#include <malloc.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wallpaperx::we {

namespace {

[[noreturn]] void leave(ScriptExit why) { ::_exit(int(why)); }

std::chrono::nanoseconds processorTime()
{
    timespec now{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return std::chrono::seconds(now.tv_sec) + std::chrono::nanoseconds(now.tv_nsec);
}

// The kernel ends the process, by SIGPROF, once it has used this much more processor time; zero for never.
void allowTime(std::chrono::seconds limit)
{
    itimerval timer{};
    timer.it_value.tv_sec = limit.count();
    if (::setitimer(ITIMER_PROF, &timer, nullptr) != 0) leave(ScriptExit::NotConfined);
}

// ---- the engine's memory ---------------------------------------------------------------------------

// Shared with the daemon (script_protocol.h): 1 + the script running now, 0 for none.
std::atomic<std::uint32_t>* running = nullptr;

// Ends the process where there is no more, rather than refuse: a refusal would be an error some script could catch.
void* orLeave(void* block)
{
    if (block == nullptr) leave(ScriptExit::OutOfMemory);
    return block;
}

// Never asked for nothing: the engine sees to that itself.
constexpr JSMallocFunctions kMemory{
    .js_calloc = [](void*, std::size_t count, std::size_t size) { return orLeave(std::calloc(count, size)); },
    .js_malloc = [](void*, std::size_t size) { return orLeave(std::malloc(size)); },
    .js_free = [](void*, void* block) { std::free(block); },
    .js_realloc = [](void*, void* block, std::size_t size) { return orLeave(std::realloc(block, size)); },
    .js_malloc_usable_size = [](const void* block) { return ::malloc_usable_size(const_cast<void*>(block)); },
};

// ---- what an answer is written into ----------------------------------------------------------------

class Writer {
public:
    template <class T> void number(T value) { m_bytes.append(reinterpret_cast<const char*>(&value), sizeof value); }
    void text(std::string_view text)
    {
        number(std::uint32_t(text.size()));
        m_bytes += text;
    }
    void raw(std::string_view bytes) { m_bytes += bytes; }
    std::string_view bytes() const { return m_bytes; }
    std::size_t size() const { return m_bytes.size(); }
    void clear() { m_bytes.clear(); }
    // Takes back what was written past `size`.
    void shrink(std::size_t size) { m_bytes.resize(size); }
    // Into its first four bytes: how many follow them.
    void nameLength()
    {
        const auto length = std::uint32_t(m_bytes.size() - sizeof(std::uint32_t));
        std::memcpy(m_bytes.data(), &length, sizeof length);
    }

private:
    std::string m_bytes;
};

// ---- the user's dates ------------------------------------------------------------------------------

// How the user's language writes a date, for script_library.js to read. Taken before the process is confined, as the
// time zone is.
struct DateWords {
    // As "de_AT.UTF-8"; "C" for none.
    std::string name;
    // The months as a date with a day has them, and as one without, "Alone": many languages write two forms.
    std::vector<std::string> days, shortDays, months, monthsAlone, shortMonths, shortMonthsAlone, halves;
    // strftime formats.
    std::string date, clock, clock12;
};

DateWords dateWords()
{
    DateWords out;
    locale_t locale = ::newlocale(LC_TIME_MASK | LC_CTYPE_MASK, "", locale_t{});
    if (locale == locale_t{}) locale = ::newlocale(LC_TIME_MASK | LC_CTYPE_MASK, "C", locale_t{});
    if (locale == locale_t{}) throw std::bad_alloc();
    const auto words = [locale](nl_item first, int count) {
        std::vector<std::string> list;
        for (int i = 0; i < count; ++i) list.emplace_back(::nl_langinfo_l(first + i, locale));
        return list;
    };
    out.name = ::nl_langinfo_l(_NL_LOCALE_NAME(LC_TIME), locale);
    out.days = words(DAY_1, 7);
    out.shortDays = words(ABDAY_1, 7);
    out.months = words(MON_1, 12);
    out.monthsAlone = words(ALTMON_1, 12);
    out.shortMonths = words(ABMON_1, 12);
    out.shortMonthsAlone = words(_NL_ABALTMON_1, 12);
    out.halves = words(AM_STR, 2);
    out.date = ::nl_langinfo_l(D_FMT, locale);
    out.clock = ::nl_langinfo_l(T_FMT, locale);
    out.clock12 = ::nl_langinfo_l(T_FMT_AMPM, locale);
    ::freelocale(locale);
    return out;
}

// The time zones a script may name, read whole: the confined process opens no file. Null when the daemon asked for none
// (script_protocol.h), or the system has none.
const std::chrono::tzdb* timeZones()
{
    if (std::getenv(kScriptZonesVariable) == nullptr) return nullptr;
    try {
        return &std::chrono::get_tzdb();
    } catch (const std::runtime_error&) {
        return nullptr;
    }
}

// ---- the engine ------------------------------------------------------------------------------------

class Engine {
public:
    Engine(const DateWords& dates, const std::chrono::tzdb* zones) : m_zones(zones)
    {
        m_runtime = JS_NewRuntime2(&kMemory, nullptr);
        m_context = m_runtime ? JS_NewContext(m_runtime) : nullptr;
        if (m_context == nullptr) leave(ScriptExit::NotPrepared);
        JS_SetContextOpaque(m_context, this);
        JS_SetCanBlock(m_runtime, false);
        JS_SetInterruptHandler(m_runtime, [](JSContext*, void* self) { return int(static_cast<Engine*>(self)->pastLimit()); }, this);
        JS_SetModuleLoaderFunc(m_runtime, nullptr, importModule, this);

        m_native = JS_NewObject(m_context);
        addFunction("load", load, 2);
        addFunction("call", call, 3);
        addFunction("change", change, 2);
        addFunction("run", run, 5);
        addFunction("playhead", playheadAt, 9);
        addFunction("particles", particles, 4);
        addFunction("note", note, 3);
        addFunction("zoneOffset", zoneOffset, 2);
        addFunction("numberOf", numberOf, 1);
        addFunction("levels", levels, 4);
        set("failed", JS_NULL);
        set("ranAway", JS_FALSE);
        set("locale", localeObject(dates));

        const JSValue library = JS_Eval(m_context, kScriptLibrary.data(), kScriptLibrary.size(), "library", JS_EVAL_TYPE_GLOBAL);
        m_library = JS_Call(m_context, library, JS_UNDEFINED, 1, &m_native);
        JS_FreeValue(m_context, library);
        if (!JS_IsObject(m_library)) leave(ScriptExit::NotPrepared);
        m_turn = JS_GetPropertyStr(m_context, m_library, "turn");
        m_stop = JS_GetPropertyStr(m_context, m_library, "stop");
    }
    // Nothing is given back: the process's end does that.

    // One request's answer, its length before it, valid until the next. `message` ends in a NUL past its end, which the engine's JSON reader needs.
    // `sound`: kScriptSoundLevels levels, or none for silence.
    std::string_view turn(double seconds, std::span<const float> sound, const std::string& message)
    {
        m_sound.fill(0);
        std::ranges::copy(sound.first(std::min(sound.size(), m_sound.size())), m_sound.begin());
        m_changes.clear();
        m_runs.clear();
        m_systems.clear();
        m_notes.clear();
        m_changeCount = m_runCount = m_systemCount = m_noteCount = 0;
        m_costs.clear();
        m_read.reset();
        const auto began = processorTime();
        JSValue arguments[] = {JS_NewFloat64(m_context, seconds), JS_UNDEFINED};
        if (!message.empty()) {
            arguments[1] = JS_ParseJSON(m_context, message.data(), message.size(), "request");
            if (JS_IsException(arguments[1])) leave(ScriptExit::NotPrepared);
        }
        double next = -1;
        const JSValue answered = JS_Call(m_context, m_turn, JS_UNDEFINED, 2, arguments);
        // No script runs here, so only one that reached into the library can make it fail, and it is not known which.
        if (JS_IsException(answered) || JS_ToFloat64(m_context, &next, answered) != 0) leave(ScriptExit::RanAway);
        JS_FreeValue(m_context, arguments[1]);
        if (m_first) {
            m_first = false;
        } else if (processorTime() - began <= kScriptFrameLimit) {
            m_slowFrames = 0;
        } else if (++m_slowFrames >= kScriptSlowFrames && !m_costs.empty()) {
            stopCostliest();
            // What it gave up is in the next answer.
            next = seconds;
        }

        const auto flag = [&](const char* name, std::uint8_t bit) {
            const JSValue value = JS_GetPropertyStr(m_context, m_library, name);
            // A getter of the library's, which reads what scripts exported.
            if (JS_IsException(value)) JS_FreeValue(m_context, JS_GetException(m_context));
            const bool set = JS_ToBool(m_context, value) == 1;
            JS_FreeValue(m_context, value);
            return set ? bit : std::uint8_t(0);
        };
        const std::uint8_t read = flag("screenRead", kScriptReadScreen) | flag("pointerRead", kScriptReadPointer);
        m_answer.clear();
        m_answer.number(std::uint32_t(0));
        m_answer.number(next);
        m_answer.number(read);
        m_answer.number(m_changeCount);
        m_answer.raw(m_changes.bytes());
        m_answer.number(m_runCount);
        m_answer.raw(m_runs.bytes());
        m_answer.number(m_systemCount);
        m_answer.raw(m_systems.bytes());
        m_answer.number(m_noteCount);
        m_answer.raw(m_notes.bytes());
        m_answer.nameLength();
        return m_answer.bytes();
    }

private:
    static Engine& of(JSContext* context) { return *static_cast<Engine*>(JS_GetContextOpaque(context)); }

    void set(const char* name, JSValue value) { JS_SetPropertyStr(m_context, m_native, name, value); }
    void addFunction(const char* name, JSCFunction* function, int parameters)
    {
        set(name, JS_NewCFunction(m_context, function, name, parameters));
    }

    JSValue localeObject(const DateWords& dates)
    {
        const JSValue out = JS_NewObject(m_context);
        const auto text = [this](const std::string& word) { return JS_NewStringLen(m_context, word.data(), word.size()); };
        const std::pair<const char*, const std::vector<std::string>*> lists[] = {
            {"days", &dates.days}, {"shortDays", &dates.shortDays}, {"months", &dates.months}, {"monthsAlone", &dates.monthsAlone},
            {"shortMonths", &dates.shortMonths}, {"shortMonthsAlone", &dates.shortMonthsAlone}, {"halves", &dates.halves}};
        for (const auto& [name, words] : lists) {
            const JSValue list = JS_NewArray(m_context);
            for (std::uint32_t i = 0; i < words->size(); ++i) JS_SetPropertyUint32(m_context, list, i, text((*words)[i]));
            JS_SetPropertyStr(m_context, out, name, list);
        }
        const std::pair<const char*, const std::string*> texts[] = {
            {"name", &dates.name}, {"date", &dates.date}, {"clock", &dates.clock}, {"clock12", &dates.clock12}};
        for (const auto& [name, word] : texts) JS_SetPropertyStr(m_context, out, name, text(*word));
        return out;
    }

    // Asked by the engine every so many steps of a script.
    bool pastLimit()
    {
        if (!m_until) return false;
        m_interrupted = m_interrupted || processorTime() > *m_until;
        return m_interrupted;
    }

    void runJobs()
    {
        JSContext* ran = nullptr;
        while (!m_interrupted && JS_ExecutePendingJob(m_runtime, &ran) != 0) {
        }
    }

    // Runs `work` as the script `index`, with the jobs it leaves behind, and gives its value; on failure
    // undefined, with native.failed saying why. `limit` is for all a script's calls in one request together.
    template <class Work> JSValue attempt(std::int32_t index, std::chrono::milliseconds limit, Work&& work)
    {
        running->store(std::uint32_t(index) + 1, std::memory_order_relaxed);
        std::chrono::nanoseconds& cost = m_costs[index];
        // From where the call before it ended, as the library's work since was for this one: a reading is a system call.
        const std::chrono::nanoseconds began = m_read ? *m_read : processorTime();
        m_until = began + limit - cost;
        m_interrupted = false;

        JSValue out = work();
        std::string why;
        if (JS_IsException(out)) why = describe(JS_GetException(m_context));
        runJobs();
        // The jobs are the whole engine's, with no way to drop them: left here, they would run as the next script's.
        if (m_interrupted && JS_IsJobPending(m_runtime)) leave(ScriptExit::RanAway);
        m_until.reset();
        m_read = processorTime();
        cost += *m_read - began;
        running->store(0, std::memory_order_relaxed);
        if (m_interrupted) why = std::format("it ran for more than {} ms", limit.count());
        if (why.empty()) return out;
        JS_FreeValue(m_context, out);
        set("failed", JS_NewStringLen(m_context, why.data(), why.size()));
        set("ranAway", JS_NewBool(m_context, m_interrupted));
        return JS_UNDEFINED;
    }

    // Takes `error`. Within the script's limit, as turning it into text may run the script's own code.
    std::string describe(JSValue error)
    {
        const auto text = [this](JSValue value) {
            std::string out;
            if (const char* read = JS_ToCString(m_context, value)) {
                out = utf8::cut(read, kMaxScriptNoteBytes / 2);
                JS_FreeCString(m_context, read);
            } else {
                JS_FreeValue(m_context, JS_GetException(m_context));
            }
            JS_FreeValue(m_context, value);
            return out;
        };
        std::string where;
        if (JS_IsError(error)) where = text(JS_GetPropertyStr(m_context, error, "stack"));
        std::string out = text(error);
        if (out.empty()) out = "an error that says nothing";
        where = where.substr(0, where.find('\n'));
        where.erase(0, std::min(where.find_first_not_of(' '), where.size()));
        return where.empty() ? out : std::format("{} ({})", out, where);
    }

    void stopCostliest()
    {
        const std::int32_t worst = std::ranges::max_element(m_costs, {}, [](const auto& one) { return one.second; })->first;
        const std::string why = std::format("the scene's scripts took more than {} ms a frame, this one the most", kScriptFrameLimit.count());
        JSValue arguments[] = {JS_NewInt32(m_context, worst), JS_NewStringLen(m_context, why.data(), why.size())};
        JS_FreeValue(m_context, JS_Call(m_context, m_stop, JS_UNDEFINED, 2, arguments));
        JS_FreeValue(m_context, arguments[1]);
    }

    static JSValue load(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        Engine& self = of(context);
        std::int32_t index = 0;
        if (JS_ToInt32(context, &index, arguments[0]) != 0) return JS_EXCEPTION;
        const JSValue exports = self.attempt(index, kScriptStartLimit, [&]() -> JSValue {
            std::size_t length = 0;
            const char* source = JS_ToCStringLen(context, &length, arguments[1]);
            if (source == nullptr) return JS_EXCEPTION;
            const JSValue compiled = JS_Eval(context, source, length, "script", JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            JS_FreeCString(context, source);
            if (JS_IsException(compiled)) return compiled;
            auto* module = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(compiled));
            const JSValue evaluated = JS_EvalFunction(context, compiled);
            if (JS_IsException(evaluated)) return evaluated;
            self.runJobs();
            const JSPromiseStateEnum state = JS_PromiseState(context, evaluated);
            const JSValue result = state == JS_PROMISE_REJECTED ? JS_PromiseResult(context, evaluated) : JS_UNDEFINED;
            JS_FreeValue(context, evaluated);
            if (state == JS_PROMISE_REJECTED) return JS_Throw(context, result);
            if (state == JS_PROMISE_PENDING) return JS_ThrowTypeError(context, "it waits at its top level");
            return JS_GetModuleNamespace(context, module);
        });
        // What it runs from here on has a limit of its own.
        self.m_costs.erase(index);
        return exports;
    }

    static JSValue call(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        Engine& self = of(context);
        std::int32_t index = 0;
        if (JS_ToInt32(context, &index, arguments[0]) != 0) return JS_EXCEPTION;
        return self.attempt(index, self.m_first ? kScriptStartLimit : kScriptCallLimit,
                            [&] { return JS_Call(context, arguments[1], JS_UNDEFINED, 1, &arguments[2]); });
    }

    // False, with nothing added, when the answer has no room for it: the rest is the notes' and what is written around both.
    static JSValue change(JSContext* context, JSValueConst, int count, JSValueConst* arguments)
    {
        Engine& self = of(context);
        Writer& changes = self.m_changes;
        std::int32_t field = 0;
        if (count < 1 || count > 5 || JS_ToInt32(context, &field, arguments[0]) != 0) return JS_EXCEPTION;
        const std::size_t before = changes.size();
        changes.number(std::uint32_t(field));
        if (count == 1) {
            changes.number(ScriptType::None);
        } else if (JS_IsString(arguments[1])) {
            std::size_t length = 0;
            const char* text = JS_ToCStringLen(context, &length, arguments[1]);
            if (text == nullptr) return JS_EXCEPTION;
            changes.number(ScriptType::Text);
            // A longer one is refused by the daemon; cut, it costs only itself.
            changes.text(utf8::cut({text, length}, kMaxScriptTextBytes));
            JS_FreeCString(context, text);
        } else {
            changes.number(JS_IsBool(arguments[1]) ? ScriptType::Bool : ScriptType(count - 1));
            for (int i = 1; i < count; ++i) {
                double number = 0;
                if (JS_ToFloat64(context, &number, arguments[i]) != 0) return JS_EXCEPTION;
                changes.number(number);
            }
        }
        if (self.overfull()) {
            changes.shrink(before);
            return JS_FALSE;
        }
        ++self.m_changeCount;
        return JS_TRUE;
    }

    bool overfull() const { return m_changes.size() + m_runs.size() + m_systems.size() + m_notes.size() + kAnswerRest > kMaxScriptAnswerBytes; }

    // As change(), of what plays: its place, and its Playback.
    static JSValue run(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        Engine& self = of(context);
        Writer& runs = self.m_runs;
        std::int32_t index = 0;
        std::array<double, 3> numbers{};
        if (JS_ToInt32(context, &index, arguments[0]) != 0) return JS_EXCEPTION;
        for (std::size_t i = 0; i < numbers.size(); ++i) {
            if (JS_ToFloat64(context, &numbers[i], arguments[2 + i]) != 0) return JS_EXCEPTION;
        }
        const std::size_t before = runs.size();
        runs.number(std::uint32_t(index));
        runs.number(std::uint8_t(JS_ToBool(context, arguments[1]) == 1));
        for (const double number : numbers) runs.number(number);
        if (self.overfull()) {
            runs.shrink(before);
            return JS_FALSE;
        }
        ++self.m_runCount;
        return JS_TRUE;
    }

    // As run(), of a particle layer: its place, and its ParticleRun.
    static JSValue particles(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        Engine& self = of(context);
        Writer& systems = self.m_systems;
        std::int32_t index = 0;
        std::array<double, 2> counts{};
        if (JS_ToInt32(context, &index, arguments[0]) != 0) return JS_EXCEPTION;
        for (std::size_t i = 0; i < counts.size(); ++i) {
            if (JS_ToFloat64(context, &counts[i], arguments[2 + i]) != 0) return JS_EXCEPTION;
        }
        const std::size_t before = systems.size();
        systems.number(std::uint32_t(index));
        systems.number(std::uint8_t(JS_ToBool(context, arguments[1]) == 1));
        // As far as a double counts one by one.
        for (const double count : counts) systems.number(std::uint64_t(count > 0 ? std::min(count, 0x1p53) : 0.0));
        if (self.overfull()) {
            systems.shrink(before);
            return JS_FALSE;
        }
        ++self.m_systemCount;
        return JS_TRUE;
    }

    // playhead() (playback.h), by the one sum the drawing has too: [frame, place, since, ended].
    static JSValue playheadAt(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        // length, fps, mode, stepped, playing, from, at, rate, seconds
        std::array<double, 9> given{};
        for (std::size_t i = 0; i < given.size(); ++i) {
            if (JS_ToFloat64(context, &given[i], arguments[i]) != 0) return JS_EXCEPTION;
        }
        const Track track{given[0], given[1], PlayMode(int(given[2]))};
        const Playhead head = playhead(track, {given[4] != 0, given[5], given[6], given[7]}, given[8],
                                       given[3] != 0 ? KeyframeTiming::Stepped : KeyframeTiming::Continuous);
        const JSValue out = JS_NewArray(context);
        JS_SetPropertyUint32(context, out, 0, JS_NewFloat64(context, head.frame));
        JS_SetPropertyUint32(context, out, 1, JS_NewFloat64(context, head.place));
        JS_SetPropertyUint32(context, out, 2, JS_NewFloat64(context, head.since));
        JS_SetPropertyUint32(context, out, 3, JS_NewBool(context, head.ended));
        return out;
    }

    static JSValue note(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        Engine& self = of(context);
        std::int32_t kind = 0;
        std::int32_t script = -1;
        std::size_t length = 0;
        if (JS_ToInt32(context, &kind, arguments[0]) != 0 || JS_ToInt32(context, &script, arguments[1]) != 0) return JS_EXCEPTION;
        // That a script runs no more is told to the last, and any other note only while there are few.
        const bool last = ScriptNoteKind(kind) == ScriptNoteKind::Stopped || ScriptNoteKind(kind) == ScriptNoteKind::Broken;
        if (last) {
            // What it took is no other's to answer for: neither this frame's time nor those before.
            self.m_costs.erase(script);
            self.m_slowFrames = 0;
        }
        if (self.m_notes.size() > (last ? kMostLastNotes : kMostNotes)) return JS_UNDEFINED;
        const char* text = JS_ToCStringLen(context, &length, arguments[2]);
        if (text == nullptr) return JS_EXCEPTION;
        ++self.m_noteCount;
        self.m_notes.number(std::uint8_t(kind));
        self.m_notes.number(script);
        self.m_notes.text(utf8::cut({text, length}, kMaxScriptNoteBytes));
        JS_FreeCString(context, text);
        return JS_UNDEFINED;
    }

    static JSValue zoneOffset(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        const std::chrono::tzdb* zones = of(context).m_zones;
        if (zones == nullptr) return JS_NULL;
        double seconds = 0;
        if (JS_ToFloat64(context, &seconds, arguments[1]) != 0) return JS_EXCEPTION;
        const char* name = JS_ToCString(context, arguments[0]);
        if (name == nullptr) return JS_EXCEPTION;
        // Rules are worked out year by year, so a date further off than any of them takes the nearest one's.
        const std::chrono::sys_seconds at{std::chrono::seconds(std::int64_t(std::clamp(seconds, -5.0e9, 7.0e9)))};
        const auto named = [name](const auto& one) { return equalsIgnoringAsciiCase(one.name(), name); };
        JSValue out = JS_UNDEFINED;
        try {
            const std::chrono::time_zone* zone = nullptr;
            if (const auto own = std::ranges::find_if(zones->zones, named); own != zones->zones.end()) {
                zone = &*own;
            } else if (const auto link = std::ranges::find_if(zones->links, named); link != zones->links.end()) {
                zone = zones->locate_zone(link->target());
            }
            if (zone != nullptr) out = JS_NewInt64(context, zone->get_info(at).offset.count());
        } catch (const std::runtime_error&) {
            // The system's data on it does not read.
        }
        JS_FreeCString(context, name);
        return out;
    }

    // levels(count, left, right, average): the sound's levels in `count` bands into the three Float32Arrays, as many as each holds.
    static JSValue levels(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        const Engine& self = of(context);
        std::int32_t count = 0;
        if (JS_ToInt32(context, &count, arguments[0]) != 0) return JS_EXCEPTION;
        if (!SoundLevels::bands(std::size_t(std::max(count, 0)))) return JS_UNDEFINED;
        const auto band = [&](std::size_t side, std::size_t index) {
            const std::span<const float, SoundLevels::kBands> of(self.m_sound.data() + side * SoundLevels::kBands, SoundLevels::kBands);
            return SoundLevels::band(of, std::size_t(count), index);
        };
        for (std::size_t which = 0; which < 3; ++which) {
            if (JS_GetTypedArrayType(arguments[1 + which]) != JS_TYPED_ARRAY_FLOAT32) continue;
            std::size_t offset = 0, length = 0, element = 0;
            const JSValue buffer = JS_GetTypedArrayBuffer(context, arguments[1 + which], &offset, &length, &element);
            if (JS_IsException(buffer)) return JS_EXCEPTION;
            std::size_t size = 0;
            std::uint8_t* bytes = JS_GetArrayBuffer(context, &size, buffer);
            JS_FreeValue(context, buffer);
            // Detached, or made smaller since.
            if (bytes == nullptr || offset > size || length > size - offset) continue;
            for (std::size_t i = 0; i < std::min(length / sizeof(float), std::size_t(count)); ++i) {
                const float level = which == 2 ? (band(0, i) + band(1, i)) / 2 : band(which, i);
                std::memcpy(bytes + offset + i * sizeof(float), &level, sizeof level);
            }
        }
        return JS_UNDEFINED;
    }

    static JSValue numberOf(JSContext* context, JSValueConst, int, JSValueConst* arguments)
    {
        std::size_t length = 0;
        const char* text = JS_ToCStringLen(context, &length, arguments[0]);
        if (text == nullptr) return JS_EXCEPTION;
        const auto number = numberArray<1>({text, length});
        JS_FreeCString(context, text);
        return number ? JS_NewFloat64(context, (*number)[0]) : JS_UNDEFINED;
    }

    // The library's own modules, and no other: a script can read no file.
    static JSModuleDef* importModule(JSContext* context, const char* name, void*)
    {
        const JSValue members = moduleMembers(context, name);
        JSPropertyEnum* names = nullptr;
        std::uint32_t count = 0;
        if (!JS_IsObject(members) || JS_GetOwnPropertyNames(context, &names, &count, members, JS_GPN_STRING_MASK) != 0) {
            JS_FreeValue(context, members);
            JS_ThrowReferenceError(context, "there is no module '%s'", name);
            return nullptr;
        }
        JSModuleDef* module = JS_NewCModule(context, name, [](JSContext* ctx, JSModuleDef* made) {
            const JSAtom atom = JS_GetModuleName(ctx, made);
            const char* own = JS_AtomToCString(ctx, atom);
            JS_FreeAtom(ctx, atom);
            if (own == nullptr) return -1;
            const JSValue values = moduleMembers(ctx, own);
            JS_FreeCString(ctx, own);
            JSPropertyEnum* keys = nullptr;
            std::uint32_t held = 0;
            int status = JS_GetOwnPropertyNames(ctx, &keys, &held, values, JS_GPN_STRING_MASK);
            for (std::uint32_t i = 0; status == 0 && i < held; ++i) {
                const char* key = JS_AtomToCString(ctx, keys[i].atom);
                if (key == nullptr) break;
                JS_SetModuleExport(ctx, made, key, JS_GetProperty(ctx, values, keys[i].atom));
                JS_FreeCString(ctx, key);
            }
            JS_FreePropertyEnum(ctx, keys, held);
            JS_FreeValue(ctx, values);
            return status;
        });
        for (std::uint32_t i = 0; module != nullptr && i < count; ++i) {
            if (const char* key = JS_AtomToCString(context, names[i].atom)) {
                JS_AddModuleExport(context, module, key);
                JS_FreeCString(context, key);
            }
        }
        JS_FreePropertyEnum(context, names, count);
        JS_FreeValue(context, members);
        return module;
    }
    static JSValue moduleMembers(JSContext* context, const char* name)
    {
        const JSValue modules = JS_GetPropertyStr(context, of(context).m_library, "modules");
        const JSValue members = JS_GetPropertyStr(context, modules, name);
        JS_FreeValue(context, modules);
        return members;
    }

    // Of an answer: the most notes may hold, and what goes around them and the changes, with room for one note more.
    static constexpr std::size_t kMostNotes = 1u << 20;
    static constexpr std::size_t kMostLastNotes = 3u << 20;
    static constexpr std::size_t kAnswerRest = 4096;

    const std::chrono::tzdb* const m_zones;
    JSRuntime* m_runtime = nullptr;
    JSContext* m_context = nullptr;
    JSValue m_native = JS_UNDEFINED;
    JSValue m_library = JS_UNDEFINED;
    JSValue m_turn = JS_UNDEFINED;
    JSValue m_stop = JS_UNDEFINED;
    // Of the call under way, on the process's own clock: nothing while the library itself runs.
    std::optional<std::chrono::nanoseconds> m_until;
    bool m_interrupted = false;
    bool m_first = true;
    int m_slowFrames = 0;
    // This request's, by script: the processor time of its calls.
    std::map<std::int32_t, std::chrono::nanoseconds> m_costs;
    // The process's clock when the last call in this request ended.
    std::optional<std::chrono::nanoseconds> m_read;
    Writer m_changes;
    Writer m_runs;
    Writer m_systems;
    Writer m_notes;
    Writer m_answer;
    std::uint32_t m_changeCount = 0;
    std::uint32_t m_runCount = 0;
    std::uint32_t m_systemCount = 0;
    std::uint32_t m_noteCount = 0;
    // This request's: SoundLevels' left, then its right.
    std::array<float, kScriptSoundLevels> m_sound{};
};

// ---- the process -----------------------------------------------------------------------------------

// False once the daemon's side is closed.
bool receiveAll(void* into, std::size_t size)
{
    auto* at = static_cast<char*>(into);
    while (size > 0) {
        const ssize_t n = ::read(STDIN_FILENO, at, size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) leave(ScriptExit::SocketFailed);
        if (n == 0) return false;
        at += n;
        size -= std::size_t(n);
    }
    return true;
}

// How much address space the process has now; nothing when the system does not say.
std::optional<std::uint64_t> addressesUsed()
{
    char text[64];
    const int file = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (file < 0) return std::nullopt;
    const ssize_t n = ::read(file, text, sizeof text - 1);
    ::close(file);
    if (n <= 0) return std::nullopt;
    text[n] = '\0';
    const std::uint64_t pages = std::strtoull(text, nullptr, 10);
    return pages == 0 ? std::nullopt : std::optional(pages * std::uint64_t(::sysconf(_SC_PAGESIZE)));
}

bool confine()
{
    // The limit is on all of it, and the C library keeps the system's whole locale archive mapped: some hundred MiB where
    // every language is installed.
    const auto used = addressesUsed();
    if (!used || !limitProcess(*used + kScriptMemoryBytes) || !limitResource(RLIMIT_NOFILE, 3)) return false;
    // The engine's Date asks gettimeofday, a real call wherever the clock cannot be read from memory, and takes a
    // refusal's garbage for the time.
    constexpr std::uint32_t also[] = {__NR_setitimer, __NR_gettimeofday};
    return allowOnlyComputing(also);
}

int serve()
{
    void* page = ::mmap(nullptr, sizeof(std::uint32_t), PROT_READ | PROT_WRITE, MAP_SHARED, STDOUT_FILENO, 0);
    if (page == MAP_FAILED) return int(ScriptExit::NotPrepared);
    running = static_cast<std::atomic<std::uint32_t>*>(page);
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free && sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t));
    const DateWords dates = dateWords();
    const std::chrono::tzdb* const zones = timeZones();
    // The zone's rules stay loaded: localtime_r(), which the engine asks, reads them once.
    ::tzset();
    if (!confine()) return int(ScriptExit::NotConfined);

    Engine engine(dates, zones);
    std::string message;
    std::array<float, kScriptSoundLevels> sound{};
    for (bool first = true;; first = false) {
        std::uint32_t size = 0;
        double seconds = 0;
        if (!receiveAll(&size, sizeof size)) return int(ScriptExit::Done);
        if (size < sizeof seconds || size > kMaxScriptRequestBytes) return int(ScriptExit::SocketFailed);
        std::uint32_t count = 0;
        if (size < sizeof seconds + sizeof count) return int(ScriptExit::SocketFailed);
        if (!receiveAll(&seconds, sizeof seconds) || !receiveAll(&count, sizeof count)) return int(ScriptExit::Done);
        if ((count != 0 && count != sound.size()) || size < sizeof seconds + sizeof count + count * sizeof(float)) return int(ScriptExit::SocketFailed);
        if (!receiveAll(sound.data(), count * sizeof(float))) return int(ScriptExit::Done);
        message.resize(size - sizeof seconds - sizeof count - count * sizeof(float));
        if (!receiveAll(message.data(), message.size())) return int(ScriptExit::Done);
        allowTime(first ? kScriptFirstTurnLimit : kScriptTurnLimit);
        const std::string_view answer = engine.turn(seconds, std::span(sound.data(), count), message);
        allowTime(std::chrono::seconds(0));
        if (!sendAll(answer)) return int(ScriptExit::SocketFailed);
        if (message.capacity() > (1u << 16)) message = {};
    }
}

} // namespace

} // namespace wallpaperx::we

int main()
{
    using namespace wallpaperx::we;
    try {
        return serve();
    } catch (const std::bad_alloc&) {
        return int(ScriptExit::OutOfMemory);
    }
}
