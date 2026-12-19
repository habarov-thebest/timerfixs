// TimerFix — точные таймеры для SA-MP.
// Интервалы не «накручиваются» тиками сервера: каждый запуск вычисляется
// по абсолютному времени std::chrono::steady_clock, поэтому дрейфа нет.

#include <chrono>
#include <list>
#include <string>
#include <vector>

#include "amx/amx.h"
#include "plugincommon.h"

using Clock = std::chrono::steady_clock;

extern void *pAMXFunctions; // определён в amxplugin.cpp

typedef void (*logprintf_t)(char *format, ...);
static logprintf_t logprintf = nullptr;

struct TimerArg {
    char        type;   // символ формата из SetTimerFixEx
    cell        num;    // числовой аргумент
    std::string str;    // строковый аргумент
};

struct FixedTimer {
    int               id;
    AMX              *owner;      // скрипт, создавший таймер (gamemode или filterscript)
    std::string       func;       // имя паблика
    bool              repeating;
    long long         interval;   // мс
    Clock::time_point next;       // абсолютное время следующего срабатывания
    std::string       format;     // пусто для обычного SetTimerFix
    std::vector<TimerArg> args;
    bool              active;
};

static std::list<FixedTimer> g_timers;
static int g_nextId = 1;

static std::string ReadAmxString(AMX *amx, cell amx_addr)
{
    cell *addr = nullptr;
    int   len  = 0;
    if (amx_GetAddr(amx, amx_addr, &addr) != AMX_ERR_NONE)
        return std::string();
    amx_StrLen(addr, &len);
    std::vector<char> buf(len + 1);
    amx_GetString(buf.data(), addr, 0, len + 1);
    return std::string(buf.data());
}

static void FireTimer(FixedTimer &t)
{
    if (t.owner == nullptr)
        return;

    int idx = -1;
    if (amx_FindPublic(t.owner, t.func.c_str(), &idx) != AMX_ERR_NONE)
        return; // паблик не найден (например, скрипт перезагружен) — просто пропускаем

    // аргументы пушатся в обратном порядке: последний параметр первым
    std::vector<cell> str_addrs;
    if (!t.format.empty()) {
        for (int i = (int)t.format.size() - 1; i >= 0; i--) {
            const TimerArg &a = t.args[i];
            if (t.format[i] == 's') {
                cell  amx_addr = 0;
                cell *phys     = nullptr;
                amx_PushString(t.owner, &amx_addr, &phys, a.str.c_str(), 0, 0);
                str_addrs.push_back(amx_addr);
            } else {
                amx_Push(t.owner, a.num);
            }
        }
    }

    amx_Exec(t.owner, nullptr, idx);

    for (cell addr : str_addrs)
        amx_Release(t.owner, addr);
}

static void RunTimers()
{
    const Clock::time_point now = Clock::now();
    for (auto it = g_timers.begin(); it != g_timers.end(); ) {
        FixedTimer &t = *it;

        if (!t.active) {                      // убит через KillTimerFix
            it = g_timers.erase(it);
            continue;
        }
        if (now < t.next) {
            ++it;
            continue;
        }

        FireTimer(t);

        if (t.active && t.repeating) {
            // абсолютная привязка: если тик задержался, следующий запуск
            // наступит по часам, а не «на 50 мс позже позднего» — дрейфа нет
            t.next += std::chrono::milliseconds(t.interval);
            if (t.next < now)
                t.next = now + std::chrono::milliseconds(t.interval);
            ++it;
        } else {
            it = g_timers.erase(it);          // одноразовый таймер: сработал и удалён
        }
    }
}

// ---------------- нативные функции ----------------

static cell AMX_NATIVE_CALL n_SetTimerFix(AMX *amx, cell *params)
{
    FixedTimer t;
    t.func = ReadAmxString(amx, params[1]);
    if (t.func.empty() || params[2] <= 0) {
        amx_RaiseError(amx, AMX_ERR_NATIVE);
        return 0;
    }
    t.owner     = amx;
    t.repeating = params[3] != 0;
    t.interval  = (long long)params[2];
    t.next      = Clock::now() + std::chrono::milliseconds(t.interval);
    t.active    = true;
    t.id        = g_nextId++;
    g_timers.push_back(t);
    return t.id;
}

static cell AMX_NATIVE_CALL n_SetTimerFixEx(AMX *amx, cell *params)
{
    FixedTimer t;
    t.func = ReadAmxString(amx, params[1]);
    if (t.func.empty() || params[2] <= 0) {
        amx_RaiseError(amx, AMX_ERR_NATIVE);
        return 0;
    }
    t.owner     = amx;
    t.repeating = params[3] != 0;
    t.interval  = (long long)params[2];
    t.format    = ReadAmxString(amx, params[4]);

    if ((int)t.format.size() != (int)params[0] - 4) { // формат не совпал с числом аргументов
        amx_RaiseError(amx, AMX_ERR_NATIVE);
        return 0;
    }

    int arg_index = 5;
    for (char c : t.format) {
        TimerArg a;
        a.type = c;
        if (c == 's') {
            a.str = ReadAmxString(amx, params[arg_index]); // копию строки храним заранее
        } else {
            cell *addr = nullptr;
            if (amx_GetAddr(amx, params[arg_index], &addr) != AMX_ERR_NONE) {
                amx_RaiseError(amx, AMX_ERR_NATIVE);
                return 0;
            }
            a.num = *addr; // int/float/bool — просто копируем cell
        }
        t.args.push_back(a);
        arg_index++;
    }

    t.next   = Clock::now() + std::chrono::milliseconds(t.interval);
    t.active = true;
    t.id     = g_nextId++;
    g_timers.push_back(t);
    return t.id;
}

static cell AMX_NATIVE_CALL n_KillTimerFix(AMX *amx, cell *params)
{
    (void)amx;
    for (auto &t : g_timers)
        if (t.id == (int)params[1])
            t.active = false;
    return 1;
}

static AMX_NATIVE_INFO g_natives[] = {
    { "SetTimerFix",   n_SetTimerFix   },
    { "SetTimerFixEx", n_SetTimerFixEx },
    { "KillTimerFix",  n_KillTimerFix  },
    { nullptr, nullptr }
};

// ---------- стандартные экспорты плагина ----------

PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
    return SUPPORTS_VERSION | SUPPORTS_AMX_NATIVES | SUPPORTS_PROCESS_TICK;
}

PLUGIN_EXPORT bool PLUGIN_CALL Load(void **ppData)
{
    pAMXFunctions = ppData[PLUGIN_DATA_AMX_EXPORTS];
    logprintf     = (logprintf_t)ppData[PLUGIN_DATA_LOGPRINTF];
    logprintf((char *)" >> TimerFix loaded (exact timers, no tick drift)");
    return true;
}

PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
    logprintf((char *)" >> TimerFix unloaded");
}

PLUGIN_EXPORT int PLUGIN_CALL AmxLoad(AMX *amx)
{
    return amx_Register(amx, g_natives, -1);
}

PLUGIN_EXPORT int PLUGIN_CALL AmxUnload(AMX *amx)
{
    // при выгрузке скрипта (например, reload filterscript) снимаем его таймеры,
    // иначе плагин попытался бы вызвать паблик в уже несуществующей машине
    for (auto it = g_timers.begin(); it != g_timers.end(); ) {
        if (it->owner == amx)
            it = g_timers.erase(it);
        else
            ++it;
    }
    return AMX_ERR_NONE;
}

PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
    RunTimers();
}
