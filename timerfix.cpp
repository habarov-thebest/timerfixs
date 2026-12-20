// TimerFix Hook — высокоточные таймеры для SA-MP / open.mp.
//
// Перехватываются СТАНДАРТНЫЕ нативы SetTimer / SetTimerEx / KillTimer /
// GetTickCount прямо в таблице натив AMX. Pawn-код менять не нужно — плагин
// полностью drop-in: загрузил в plugins/, добавил в конфиг — и все таймеры
// сервера стали точными.
//
// Точность: коллбеки исполняются из отдельного потока по абсолютному времени
// std::chrono::steady_clock — с точностью до миллисекунд, в обход тиков.
//
// Безопасный режим: соберите с /DTIMERFIX_SAFE_MODE — коллбеки будут
// исполняться в основном потоке сервера из ProcessTick (точность ~50 мс,
// но нулевой риск гонок). По умолчанию — потоковый режим.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "amx/amx.h"
#include "plugincommon.h"

using Clock = std::chrono::steady_clock;

extern void *pAMXFunctions; // определён в amxplugin.cpp

typedef void (*logprintf_t)(char *format, ...);
static logprintf_t logprintf = nullptr;

// ---------------- данные таймеров ----------------

struct TimerArg {
    bool        is_str;
    cell        num;
    std::string str;
};

struct FixedTimer {
    int               id;
    AMX              *owner;
    std::string       func;
    bool              repeating;
    long long         interval;   // мс
    Clock::time_point next;       // абсолютное время следующего срабатывания
    std::string       format;     // пусто для обычного SetTimer
    std::vector<TimerArg> args;
    bool              active;
};

static std::list<FixedTimer>    g_timers;
static int                      g_nextId = 1;
static std::mutex               g_mx;
static std::condition_variable  g_cv;
static std::thread              g_thread;
static volatile bool            g_running = false;

// оригиналы натив (сохраняем на всякий случай, сами не вызываем)
static AMX_NATIVE orig_SetTimer     = nullptr;
static AMX_NATIVE orig_SetTimerEx   = nullptr;
static AMX_NATIVE orig_KillTimer    = nullptr;
static AMX_NATIVE orig_GetTickCount = nullptr;

// ---------------- вспомогательное ----------------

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

// Полная структура AMX в этой сборке SDK не определена, но по стандарту Pawn
// первым её полем всегда идёт base. Читаем базу через свой слепок раскладки.
struct TF_Amx {
    unsigned char *base;
    // остальные поля не нужны — раскладка дальше не используется
};

// Свои определения раскладок AMX — не зависят от версии amx.h:
// не во всех SDK-сборках объявлены AMX_HEADER и AMX_FUNCSTUB.
struct TF_AmxHeader {
    int32_t  size;          // размер файла .amx
    uint16_t magic;         // 0xF1E0
    uint8_t  file_version;
    uint8_t  amx_version;
    uint16_t flags;
    uint16_t defsize;       // размер записи в таблицах (обычно 8)
    int32_t  cod, dat, hea, stp, cip;
    int32_t  publics;
    int32_t  natives;       // смещение таблицы натив
    int32_t  libraries;     // смещение таблицы библиотек (граница таблицы натив)
    int32_t  pubvars;
    int32_t  tags;
    int32_t  nametable;
};

// Перехват нативы: правим адрес прямо в таблице натив конкретного AMX.
// Собственная реализация того же приёма, что и amx_Redirect из SDK.
static void RedirectNative(AMX *amx, const char *name, AMX_NATIVE repl, AMX_NATIVE *store)
{
    if (amx == nullptr)
        return;

    TF_Amx *tf = (TF_Amx *)amx;
    if (tf->base == nullptr)
        return;

    TF_AmxHeader *hdr = (TF_AmxHeader *)tf->base;
    if (hdr->magic != 0xF1E0 || hdr->defsize < 8)
        return;

    unsigned char *table = tf->base + hdr->natives;
    int num = (int)((tf->base + hdr->libraries) - table) / hdr->defsize;

    for (int i = 0; i < num; i++) {
        unsigned char *rec = table + i * hdr->defsize;
        const char *nname = (const char *)tf->base + *(uint32_t *)(rec + hdr->defsize - 4);
        if (strcmp(nname, name) == 0) {
            if (store)
                *store = (AMX_NATIVE)*(uintptr_t *)rec;
            *(uintptr_t *)rec = (uintptr_t)repl;
            return;
        }
    }
}
// ---------------- исполнение коллбеков ----------------

// Снимок таймера: копируем всё под блокировкой, исполняем уже без неё.
// Так хуки (SetTimer и т. д.), вызываемые из коллбека, не упрутся в мьютекс.
struct Invocation {
    AMX                  *owner;
    std::string           func;
    std::string           format;
    std::vector<TimerArg> args;
};

static void ExecuteInvocation(const Invocation &inv)
{
    if (inv.owner == nullptr)
        return;

    int idx = -1;
    if (amx_FindPublic(inv.owner, inv.func.c_str(), &idx) != AMX_ERR_NONE)
        return; // паблик не найден (скрипт перезагружен) — пропускаем

    // аргументы пушатся в обратном порядке: последний параметр первым
    std::vector<cell> str_addrs;
    for (int i = (int)inv.format.size() - 1; i >= 0; i--) {
        const TimerArg &a = inv.args[i];
        if (inv.format[i] == 's') {
            cell  addr = 0;
            cell *phys = nullptr;
            amx_PushString(inv.owner, &addr, &phys, a.str.c_str(), 0, 0);
            str_addrs.push_back(addr);
        } else {
            amx_Push(inv.owner, a.num);
        }
    }

    amx_Exec(inv.owner, nullptr, idx);

    for (cell a : str_addrs)
        amx_Release(inv.owner, a);
}

// Собирает все «просроченные» таймеры и исполняет их. Вызывается либо из
// таймерного потока, либо из ProcessTick (в SAFE_MODE).
static void PumpExpired()
{
    std::vector<Invocation> batch;
    const Clock::time_point now = Clock::now();

    {
        std::lock_guard<std::mutex> lock(g_mx);
        for (auto it = g_timers.begin(); it != g_timers.end(); ) {
            FixedTimer &t = *it;

            if (!t.active) {                 // убит через KillTimer
                it = g_timers.erase(it);
                continue;
            }
            if (now < t.next) {
                ++it;
                continue;
            }

            Invocation inv;
            inv.owner  = t.owner;
            inv.func   = t.func;
            inv.format = t.format;
            inv.args   = t.args;
            batch.push_back(std::move(inv));

            if (t.active && t.repeating) {
                // абсолютная сетка: догоняем по часам, а не «на 50 мс позже»
                t.next += std::chrono::milliseconds(t.interval);
                if (t.next < now)
                    t.next = now + std::chrono::milliseconds(t.interval);
                ++it;
            } else {
                it = g_timers.erase(it);     // одноразовый: сработал и удалён
            }
        }
    } // мьютекс отпущен — коллбеки зовём без него

    for (const Invocation &inv : batch)
        ExecuteInvocation(inv);
}

// ---------------- таймерный поток ----------------

static void ThreadMain()
{
    std::unique_lock<std::mutex> lock(g_mx);
    while (g_running) {
        // ближайший дедлайн среди активных таймеров
        Clock::time_point next = Clock::time_point::max();
        for (const FixedTimer &t : g_timers)
            if (t.active && t.next < next)
                next = t.next;

        if (next == Clock::time_point::max())
            g_cv.wait(lock);                 // таймеров нет — спим до первого
        else
            g_cv.wait_until(lock, next);     // спим ровно до дедлайна

        if (!g_running)
            break;

        lock.unlock();
        PumpExpired();
        lock.lock();
    }
}

// ---------------- создание / убийство таймеров ----------------

static cell CreateTimer(AMX *amx, const std::string &func, cell interval,
                        bool repeating, const std::string &format,
                        std::vector<TimerArg> &&args)
{
    int id;
    {
        std::lock_guard<std::mutex> lock(g_mx);
        FixedTimer t;
        id          = g_nextId++;
        t.id        = id;
        t.owner     = amx;
        t.func      = func;
        t.repeating = repeating;
        t.interval  = (long long)interval;
        t.next      = Clock::now() + std::chrono::milliseconds(t.interval);
        t.format    = format;
        t.args      = std::move(args);
        t.active    = true;
        g_timers.push_back(std::move(t));
    }
    g_cv.notify_one();
    return id;
}

// ---------------- перехваченные нативы ----------------

static cell AMX_NATIVE_CALL H_SetTimer(AMX *amx, cell *params)
{
    if (params[0] < 3 * (cell)sizeof(cell))
        return 0;
    std::string func = ReadAmxString(amx, params[1]);
    if (func.empty() || params[2] < 0)
        return 0;
    // SetTimer(funcname[], interval, repeating)
    return CreateTimer(amx, func, params[2], params[3] != 0, "", {});
}

static cell AMX_NATIVE_CALL H_SetTimerEx(AMX *amx, cell *params)
{
    if (params[0] < 4 * (cell)sizeof(cell))
        return 0;
    std::string func   = ReadAmxString(amx, params[1]);
    std::string format = ReadAmxString(amx, params[4]);
    if (func.empty() || params[2] < 0)
        return 0;

    int nargs = (int)(params[0] / sizeof(cell));
    if ((int)format.size() != nargs - 4)
        return 0;

    std::vector<TimerArg> args;
    for (int i = 0; i < (int)format.size(); i++) {
        cell p = params[5 + i];
        TimerArg a;
        if (format[i] == 's') {
            a.is_str = true;
            a.num    = 0;
            a.str    = ReadAmxString(amx, p);   // копируем строку заранее
        } else {
            a.is_str = false;
            a.num    = p;                       // i/d/f/b — просто cell
            a.str.clear();
        }
        args.push_back(std::move(a));
    }
    // SetTimerEx(funcname[], interval, repeating, format[], ...)
    return CreateTimer(amx, func, params[2], params[3] != 0, format, std::move(args));
}

static cell AMX_NATIVE_CALL H_KillTimer(AMX *amx, cell *params)
{
    (void)amx;
    if (params[0] < (cell)sizeof(cell))
        return 0;
    {
        std::lock_guard<std::mutex> lock(g_mx);
        for (auto &t : g_timers)
            if (t.id == (int)params[1]) {
                t.active = false;
                break;
            }
    }
    g_cv.notify_one();
    return 1;
}

static cell AMX_NATIVE_CALL H_GetTickCount(AMX *amx, cell *params)
{
    (void)amx;
    (void)params;
    // монотонные миллисекунды вместо системных: у системного GetTickCount
    // на Windows гранулярность ~15 мс, у нас — микросекундная
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count();
    return (cell)(int32_t)(uint32_t)ms; // с заворачиванием через ~49 дней, как ваниль
}

// ---------------- экспорты плагина ----------------

PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
    return SUPPORTS_VERSION | SUPPORTS_AMX_NATIVES
#if !defined(TIMERFIX_SAFE_MODE)
        | SUPPORTS_PROCESS_TICK
#endif
        ;
}

PLUGIN_EXPORT bool PLUGIN_CALL Load(void **ppData)
{
    pAMXFunctions = ppData[PLUGIN_DATA_AMX_EXPORTS];
    logprintf     = (logprintf_t)ppData[PLUGIN_DATA_LOGPRINTF];
    logprintf((char *)" >> TimerFix Hook loaded (drop-in, ms precision)");
#if !defined(TIMERFIX_SAFE_MODE)
    g_running = true;
    g_thread  = std::thread(ThreadMain);
#endif
    return true;
}

PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
#if !defined(TIMERFIX_SAFE_MODE)
    {
        std::lock_guard<std::mutex> lock(g_mx);
        g_running = false;
    }
    g_cv.notify_all();
    if (g_thread.joinable())
        g_thread.join();
#endif
    logprintf((char *)" >> TimerFix Hook unloaded");
}

PLUGIN_EXPORT int PLUGIN_CALL AmxLoad(AMX *amx)
{
    RedirectNative(amx, "SetTimer",     H_SetTimer,     &orig_SetTimer);
    RedirectNative(amx, "SetTimerEx",   H_SetTimerEx,   &orig_SetTimerEx);
    RedirectNative(amx, "KillTimer",    H_KillTimer,    &orig_KillTimer);
    RedirectNative(amx, "GetTickCount", H_GetTickCount, &orig_GetTickCount);
    return AMX_ERR_NONE;
}

PLUGIN_EXPORT int PLUGIN_CALL AmxUnload(AMX *amx)
{
    // при выгрузке скрипта снимаем его таймеры,
    // иначе плагин попытался бы вызвать паблик в уже несуществующей машине
    {
        std::lock_guard<std::mutex> lock(g_mx);
        for (auto it = g_timers.begin(); it != g_timers.end(); ) {
            if (it->owner == amx)
                it = g_timers.erase(it);
            else
                ++it;
        }
    }
    g_cv.notify_all();
    return AMX_ERR_NONE;
}

#if !defined(TIMERFIX_SAFE_MODE)
PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
    // в потоковом режиме ничего не делаем — коллбеки зовёт таймерный поток
    (void)0;
}
#else
PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
    PumpExpired();
}
#endif
