// TimerFix Lite — точные таймеры для SA-MP / open.mp. Версия без STL.
//
// Перехватываются стандартные нативы SetTimer / SetTimerEx / KillTimer /
// GetTickCount прямо в таблице натив AMX — плагин полностью drop-in.
// Дополнительно регистрируются старые имена SetTimerFix / SetTimerFixEx /
// KillTimerFix для совместимости с существующим Pawn-кодом.
//
// Точность: коллбеки исполняются в основном потоке сервера из ProcessTick
// по абсолютному времени (монотонные часы с миллисекундным разрешением).
// Дрейф не накапливается: следующий запуск считается от «идеальной» сетки,
// а не от момента предыдущего срабатывания. Гранулярность — тик сервера.
//
// Сборка: без STL, без RTTI, без исключений, без потоков — DLL выходит
// порядка 10-20 КБ.

#include <string.h>
#include <stdint.h>

#include "amx/amx.h"
#include "plugincommon.h"

#ifdef _WIN32
  #include <windows.h>
#else
  #include <time.h>
#endif

extern void *pAMXFunctions; // определён в amxplugin.cpp

typedef void (*logprintf_t)(char *format, ...);
static logprintf_t logprintf = nullptr;

// ---------------- монотонные часы ----------------

#ifdef _WIN32
static LARGE_INTEGER g_qpcFreq;
static bool          g_qpcOk = false;
#endif

static long long NowMs()
{
#ifdef _WIN32
    if (g_qpcOk) {
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        return (long long)c.QuadPart * 1000LL / (long long)g_qpcFreq.QuadPart;
    }
    return (long long)GetTickCount();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
#endif
}

// ---------------- данные таймеров ----------------

#define TF_MAX_TIMERS  1024  // максимум одновременных таймеров
#define TF_MAX_FUNC    64    // максимум символов в имени паблика
#define TF_MAX_FORMAT  16    // максимум аргументов у SetTimerEx
#define TF_MAX_STR     128   // максимум символов в строковом аргументе

struct TimerArg {
    bool is_str;
    cell num;
    char str[TF_MAX_STR];
};

struct FixedTimer {
    int       id;
    AMX      *owner;
    bool      repeating;
    bool      active;
    long long interval;         // мс
    long long next;             // абсолютное время следующего срабатывания, мс
    char      func[TF_MAX_FUNC];
    char      format[TF_MAX_FORMAT];
    int       nargs;
    TimerArg  args[TF_MAX_FORMAT];
};

static FixedTimer g_timers[TF_MAX_TIMERS];
static int        g_timerCount = 0;
static int        g_nextId     = 1;

// оригиналы натив (сохраняем, сами не вызываем)
static AMX_NATIVE orig_SetTimer     = nullptr;
static AMX_NATIVE orig_SetTimerEx   = nullptr;
static AMX_NATIVE orig_KillTimer    = nullptr;
static AMX_NATIVE orig_GetTickCount = nullptr;

// ---------------- вспомогательное ----------------

// читает Pawn-строку в буфер; возвращает длину или -1 при ошибке
static int ReadAmxStr(AMX *amx, cell amx_addr, char *buf, int bufsize)
{
    cell *addr = nullptr;
    int   len  = 0;
    if (amx_GetAddr(amx, amx_addr, &addr) != AMX_ERR_NONE)
        return -1;
    amx_StrLen(addr, &len);
    if (len < 0)
        len = 0;
    if (len > bufsize - 1)
        len = bufsize - 1; // обрезаем длинные строки, не падаем
    if (len > 0)
        amx_GetString(buf, addr, 0, len + 1);
    buf[len] = '\0';
    return len;
}

// Полная структура AMX в этой сборке SDK не определена, но по стандарту Pawn
// первым её полем всегда идёт base. Читаем базу через свой слепок раскладки.
struct TF_Amx {
    unsigned char *base;
};

// Свои определения раскладок AMX — не зависят от версии amx.h.
struct TF_AmxHeader {
    int32_t  size;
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

static void FireTimer(FixedTimer *t)
{
    if (t->owner == nullptr)
        return;

    int idx = -1;
    if (amx_FindPublic(t->owner, t->func, &idx) != AMX_ERR_NONE)
        return; // паблик не найден (скрипт перезагружен) — просто пропускаем

    // аргументы пушатся в обратном порядке: последний параметр первым
    cell str_addrs[TF_MAX_FORMAT];
    int  nstr = 0;
    for (int i = t->nargs - 1; i >= 0; i--) {
        if (t->format[i] == 's') {
            cell  amx_addr = 0;
            cell *phys     = nullptr;
            amx_PushString(t->owner, &amx_addr, &phys, t->args[i].str, 0, 0);
            str_addrs[nstr++] = amx_addr;
        } else {
            amx_Push(t->owner, t->args[i].num);
        }
    }

    amx_Exec(t->owner, nullptr, idx);

    for (int i = 0; i < nstr; i++)
        amx_Release(t->owner, str_addrs[i]);
}

static void RunTimers()
{
    const long long now = NowMs();
    for (int i = 0; i < g_timerCount; ) {
        FixedTimer *t = &g_timers[i];

        if (!t->active) {                       // убит через KillTimer
            *t = g_timers[g_timerCount - 1];    // swap-remove: порядок не важен
            g_timerCount--;
            continue;
        }
        if (now < t->next) {
            i++;
            continue;
        }

        FireTimer(t);

        if (t->active && t->repeating) {
            // абсолютная сетка: догоняем по часам, а не «на тик позже»
            t->next += t->interval;
            if (t->next < now)
                t->next = now + t->interval;
            i++;
        } else {
            *t = g_timers[g_timerCount - 1];    // одноразовый: сработал и удалён
            g_timerCount--;
        }
    }
}

// ---------------- создание / убийство таймеров ----------------

static cell CreateTimer(AMX *amx, const char *func, cell interval,
                        bool repeating, const char *format,
                        const TimerArg *args, int nargs)
{
    if (func[0] == '\0' || interval < 0 || nargs > TF_MAX_FORMAT)
        return 0;
    if (g_timerCount >= TF_MAX_TIMERS)
        return 0; // пул переполнен — ведём себя как обычный SetTimer при ошибке

    FixedTimer *t = &g_timers[g_timerCount++];
    t->id        = g_nextId++;
    t->owner     = amx;
    t->repeating = repeating;
    t->active    = true;
    t->interval  = (long long)interval;
    t->next      = NowMs() + t->interval;
    t->nargs     = nargs;
    strncpy(t->func, func, TF_MAX_FUNC - 1);
    t->func[TF_MAX_FUNC - 1] = '\0';
    format = format ? format : "";
    strncpy(t->format, format, TF_MAX_FORMAT - 1);
    t->format[TF_MAX_FORMAT - 1] = '\0';
    for (int i = 0; i < nargs; i++)
        t->args[i] = args[i];
    return t->id;
}

// ---------------- перехваченные нативы ----------------

static cell AMX_NATIVE_CALL H_SetTimer(AMX *amx, cell *params)
{
    if (params[0] < 3 * (cell)sizeof(cell))
        return 0;
    char func[TF_MAX_FUNC];
    if (ReadAmxStr(amx, params[1], func, sizeof(func)) < 0)
        return 0;
    // SetTimer(funcname[], interval, repeating)
    return CreateTimer(amx, func, params[2], params[3] != 0, "", nullptr, 0);
}

static cell AMX_NATIVE_CALL H_SetTimerEx(AMX *amx, cell *params)
{
    if (params[0] < 4 * (cell)sizeof(cell))
        return 0;
    char func[TF_MAX_FUNC];
    char format[TF_MAX_FORMAT];
    if (ReadAmxStr(amx, params[1], func, sizeof(func)) < 0)
        return 0;
    if (ReadAmxStr(amx, params[4], format, sizeof(format)) < 0)
        return 0;
    if (func[0] == '\0' || params[2] < 0)
        return 0;

    int nargs = (int)(params[0] / sizeof(cell));
    int flen  = (int)strlen(format);
    if (flen != nargs - 4)
        return 0;

    TimerArg args[TF_MAX_FORMAT];
    for (int i = 0; i < flen; i++) {
        cell p = params[5 + i];
        if (format[i] == 's') {
            args[i].is_str = true;
            args[i].num    = 0;
            if (ReadAmxStr(amx, p, args[i].str, sizeof(args[i].str)) < 0)
                return 0;
        } else {
            // i/d/f/b — значение передаётся значением, копируем cell
            args[i].is_str = false;
            args[i].num    = p;
            args[i].str[0] = '\0';
        }
    }
    // SetTimerEx(funcname[], interval, repeating, format[], ...)
    return CreateTimer(amx, func, params[2], params[3] != 0, format, args, flen);
}

static cell AMX_NATIVE_CALL H_KillTimer(AMX *amx, cell *params)
{
    (void)amx;
    if (params[0] < (cell)sizeof(cell))
        return 0;
    for (int i = 0; i < g_timerCount; i++)
        if (g_timers[i].id == (int)params[1]) {
            g_timers[i].active = false;
            break;
        }
    return 1;
}

static cell AMX_NATIVE_CALL H_GetTickCount(AMX *amx, cell *params)
{
    (void)amx;
    (void)params;
    // монотонные миллисекунды вместо системных: у системного GetTickCount
    // на Windows гранулярность ~15 мс, у QueryPerformanceCounter — микросекунды
    return (cell)(int32_t)(uint32_t)NowMs(); // с заворачиванием через ~49 дней, как ваниль
}

// ---------------- экспорты плагина ----------------

PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
    return SUPPORTS_VERSION | SUPPORTS_AMX_NATIVES | SUPPORTS_PROCESS_TICK;
}

PLUGIN_EXPORT bool PLUGIN_CALL Load(void **ppData)
{
    pAMXFunctions = ppData[PLUGIN_DATA_AMX_EXPORTS];
    logprintf     = (logprintf_t)ppData[PLUGIN_DATA_LOGPRINTF];
#ifdef _WIN32
    g_qpcOk = QueryPerformanceFrequency(&g_qpcFreq) && g_qpcFreq.QuadPart > 0;
#endif
    g_timerCount = 0;
    g_nextId     = 1;
    logprintf((char *)" >> TimerFix Lite loaded (drop-in, no-STL build)");
    return true;
}

PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
    g_timerCount = 0;
    logprintf((char *)" >> TimerFix Lite unloaded");
}

PLUGIN_EXPORT int PLUGIN_CALL AmxLoad(AMX *amx)
{
    // перехват стандартных натив — drop-in режим
    RedirectNative(amx, "SetTimer",     H_SetTimer,     &orig_SetTimer);
    RedirectNative(amx, "SetTimerEx",   H_SetTimerEx,   &orig_SetTimerEx);
    RedirectNative(amx, "KillTimer",    H_KillTimer,    &orig_KillTimer);
    RedirectNative(amx, "GetTickCount", H_GetTickCount, &orig_GetTickCount);

    // регистрация старых имён для совместимости с Pawn-кодом,
    // который уже написан под SetTimerFix / timerfix.inc
    AMX_NATIVE_INFO compat[] = {
        { "SetTimerFix",   H_SetTimer   },
        { "SetTimerFixEx", H_SetTimerEx },
        { "KillTimerFix",  H_KillTimer  },
        { nullptr, nullptr }
    };
    amx_Register(amx, compat, -1);

    return AMX_ERR_NONE;
}

PLUGIN_EXPORT int PLUGIN_CALL AmxUnload(AMX *amx)
{
    // при выгрузке скрипта (например, reload filterscript) снимаем его таймеры,
    // иначе плагин попытался бы вызвать паблик в уже несуществующей машине
    for (int i = 0; i < g_timerCount; ) {
        if (g_timers[i].owner == amx) {
            g_timers[i] = g_timers[g_timerCount - 1];
            g_timerCount--;
        } else {
            i++;
        }
    }
    return AMX_ERR_NONE;
}

PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
    RunTimers();
}
