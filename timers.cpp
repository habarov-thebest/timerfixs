/*
 * timers - drop-in timer replacement for SA-MP / open.mp
 * Perехватывает SetTimer, SetTimerEx, KillTimer и GetTickCount.
 * Самодостаточный файл: не требует plugincommon.h, только amxplugin.cpp из SDK.
 * Без STL, без потоков, без new - только realloc/free.
 * Коллбеки исполняются в основном потоке из ProcessTick.
 */

#include <stdint.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#endif

/* --- базовые типы Pawn/AMX (совместимо с SDK) --- */

typedef int32_t cell;

typedef struct tagAMX AMX;

#if defined(_MSC_VER)
#define AMX_NATIVE_CALL __cdecl
#else
#define AMX_NATIVE_CALL
#endif

typedef cell (AMX_NATIVE_CALL *AMX_NATIVE)(AMX *amx, cell *params);

typedef struct tagAMX_NATIVE_INFO {
    const char *name;
    AMX_NATIVE func;
} AMX_NATIVE_INFO;

#if defined(_MSC_VER)
#define PLUGIN_EXPORT __declspec(dllexport)
#else
#define PLUGIN_EXPORT
#endif
#define PLUGIN_CALL

/* --- amx-функции: реализацию даёт amxplugin.cpp --- */

extern "C" int   amx_Register(AMX *amx, const AMX_NATIVE_INFO *nativelist, int number);
extern "C" int   amx_FindPublic(AMX *amx, const char *name, int *index);
extern "C" int   amx_Exec(AMX *amx, cell *retval, int index);
extern "C" int   amx_Push(AMX *amx, cell value);
extern "C" int   amx_Allot(AMX *amx, int cells, cell *amx_addr, cell **phys_addr);
extern "C" int   amx_Release(AMX *amx, cell amx_addr);
extern "C" int   amx_SetString(cell *dest, const char *source, int pack, int use_wchar, size_t size);
extern "C" int   amx_GetAddr(AMX *amx, cell amx_addr, cell **phys_addr);

/* --- конфигурация --- */

#define NAME_LEN   64   /* максимум символов в имени паблика */
#define STR_LEN    32   /* максимум символов в одном строковом аргументе */
#define MAX_ARGS   8    /* максимум аргументов в SetTimerEx */

/* --- структура таймера --- */

struct FixedTimer
{
    int   id;                       /* стабильный идентификатор */
    AMX  *amx;                      /* владеющий скрипт */
    char  name[NAME_LEN];           /* имя паблика */
    int   interval;                 /* мс между срабатываниями */
    long long next;                 /* абсолютный дедлайн, монотонная сетка */
    bool  repeating;
    bool  dead;                     /* помечен к удалению */
    int   argc;
    char  fmt[MAX_ARGS];            /* типы аргументов: 'i','f','s' */
    cell  vals[MAX_ARGS];           /* скалярные аргументы */
    char  strs[MAX_ARGS][STR_LEN];  /* строковые аргументы */
};

static FixedTimer* g_timers   = nullptr;
static int   g_count    = 0;
static int   g_capacity = 0;
static int   g_nextId   = 1;
static bool  g_dirty    = false;     /* есть ли dead-записи к компактации */
static long long g_start = 0;

/* --- монотонное время --- */

static long long MonoMs()
{
#if defined(_WIN32)
    static long long freq = 0;
    LARGE_INTEGER f, now;
    if (freq == 0)
    {
        QueryPerformanceFrequency(&f);
        freq = (long long)f.QuadPart;
    }
    QueryPerformanceCounter(&now);
    return (long long)now.QuadPart * 1000LL / freq;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
#endif
}

/* --- динамический массив без STL --- */

static bool EnsureCapacity()
{
    if (g_count < g_capacity)
        return true;
    int newCap = (g_capacity == 0) ? 64 : g_capacity * 2;
    FixedTimer *p = (FixedTimer*)realloc(g_timers, (size_t)newCap * sizeof(FixedTimer));
    if (p == nullptr)
        return false;
    g_timers = p;
    g_capacity = newCap;
    return true;
}

static int FindById(int id)
{
    for (int i = 0; i < g_count; i++)
        if (g_timers[i].id == id)
            return i;
    return -1;
}

static void Compact();

/* --- чтение Pawn-строки --- */

static bool ReadAmxString(AMX *amx, cell addr, char *out, size_t outLen)
{
    cell *p = nullptr;
    if (amx_GetAddr(amx, addr, &p) != 0 || p == nullptr)
        return false;
    size_t n = 0;
    while (n + 1 < outLen && p[n] != 0)
    {
        out[n] = (char)(p[n] & 0xFF);
        n++;
    }
    out[n] = '\0';
    return true;
}

/* --- создание таймера (общий путь SetTimer/SetTimerEx) --- */

static cell MakeTimer(AMX *amx, cell addrName, cell addrFmt, cell intervalCell,
                      bool repeating, int argc, cell *args)
{
    if (!EnsureCapacity())
        return 0;
    if (argc > MAX_ARGS)
        return 0;

    FixedTimer *t = &g_timers[g_count];

    if (!ReadAmxString(amx, addrName, t->name, NAME_LEN))
        return 0;

    char fmt[MAX_ARGS + 1];
    if (!ReadAmxString(amx, addrFmt, fmt, sizeof(fmt)))
        return 0;

    int realArgc = 0;
    for (int i = 0; fmt[i] != '\0'; i++)
    {
        char c = fmt[i];
        if (c == 'i' || c == 'd' || c == 'f' || c == 's')
        {
            if (realArgc >= MAX_ARGS || realArgc >= argc)
                return 0;
            t->fmt[realArgc] = c;
            if (c == 's')
            {
                /* строка из Pawn: скопировать в свой буфер */
                char tmp[STR_LEN];
                if (!ReadAmxString(amx, args[realArgc], tmp, STR_LEN))
                    return 0;
                memcpy(t->strs[realArgc], tmp, STR_LEN);
                t->vals[realArgc] = 0;
            }
            else
            {
                t->vals[realArgc] = args[realArgc];
            }
            realArgc++;
        }
    }

    int interval = (int)intervalCell;
    if (interval < 0)
        interval = 0;

    t->amx       = amx;
    t->argc      = realArgc;
    t->interval  = interval;
    t->repeating = repeating;
    t->dead      = false;
    t->id        = g_nextId++;
    t->next      = MonoMs() + (long long)interval;

    g_count++;
    return (cell)t->id;
}

/* --- вызов паблика с аргументами --- */

static void RunTimer(FixedTimer *slot)
{
    int index = -1;
    if (amx_FindPublic(slot->amx, slot->name, &index) != 0 || index < 0)
    {
        slot->dead = true;      /* паблика нет - таймер не нужен */
        g_dirty = true;
        return;
    }

    cell addrs[MAX_ARGS];
    cell firstAllot = 0;

    /* первый проход: выделить строки (или отказаться, если память кончилась) */
    for (int i = 0; i < slot->argc; i++)
    {
        addrs[i] = 0;
        if (slot->fmt[i] != 's')
            continue;
        cell amxAddr = 0;
        cell *phys = nullptr;
        const char *s = slot->strs[i];
        size_t len = strlen(s) + 1;
        int cells = (int)((len + sizeof(cell) - 1) / sizeof(cell)) + 1;
        if (amx_Allot(slot->amx, cells, &amxAddr, &phys) != 0 || phys == nullptr)
        {
            if (firstAllot != 0)
                amx_Release(slot->amx, firstAllot);
            return;
        }
        amx_SetString(phys, s, 0, 0, len);
        if (firstAllot == 0)
            firstAllot = amxAddr;
        addrs[i] = amxAddr;
    }

    /* второй проход: пуш в обратном порядке (первый параметр пушится последним) */
    for (int i = slot->argc - 1; i >= 0; i--)
        amx_Push(slot->amx, (slot->fmt[i] == 's') ? addrs[i] : slot->vals[i]);

    cell ret = 0;
    amx_Exec(slot->amx, &ret, index);

    if (firstAllot != 0)
        amx_Release(slot->amx, firstAllot);
}

/* --- нативы --- */

static cell AMX_NATIVE_CALL N_SetTimer(AMX *amx, cell *params)
{
    /* (const name[], const fmt[], interval, bool:repeating) */
    return MakeTimer(amx, params[1], params[2], params[3], params[4] != 0, 0, nullptr);
}

static cell AMX_NATIVE_CALL N_SetTimerEx(AMX *amx, cell *params)
{
    /* (const name[], const fmt[], interval, bool:repeating, ...) */
    int cells = (int)(params[0] / sizeof(cell));
    int argc = cells - 4;
    if (argc < 0)
        return 0;
    cell *args = &params[5];
    /* args[0..argc-1] - значения; для строк нужен их адрес: параметры лежат подряд */
    return MakeTimer(amx, params[1], params[2], params[3], params[4] != 0, argc, args);
}

static cell AMX_NATIVE_CALL N_KillTimer(AMX *amx, cell *params)
{
    int idx = FindById((int)params[1]);
    if (idx < 0)
        return 0;
    g_timers[idx].dead = true;
    g_dirty = true;
    return 1;
}

static cell AMX_NATIVE_CALL N_GetTickCount(AMX *amx, cell *params)
{
    return (cell)MonoMs();
}

static AMX_NATIVE_INFO g_natives[] =
{
    { "SetTimer",     N_SetTimer     },
    { "SetTimerEx",   N_SetTimerEx   },
    { "KillTimer",    N_KillTimer    },
    { "GetTickCount", N_GetTickCount },
    { nullptr,        nullptr        }
};

/* --- экспорты плагина --- */

extern "C" PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
    return 0x20000 | 0x2 | 0x4;   /* SUPPORTS_VERSION | AMX_NATIVES | PROCESS_TICK */
}

extern "C" PLUGIN_EXPORT bool PLUGIN_CALL Load(void **ppData)
{
    g_start = MonoMs();
    return true;
}

extern "C" PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
    free(g_timers);
    g_timers = nullptr;
    g_count = 0;
    g_capacity = 0;
}

extern "C" PLUGIN_EXPORT void PLUGIN_CALL AmxLoad(AMX *amx)
{
    amx_Register(amx, g_natives, -1);
}

extern "C" PLUGIN_EXPORT void PLUGIN_CALL AmxUnload(AMX *amx)
{
    /* убрать таймеры только выгружаемого скрипта */
    for (int i = 0; i < g_count; i++)
    {
        if (g_timers[i].amx == amx)
        {
            g_timers[i].dead = true;
            g_dirty = true;
        }
    }
    Compact();
}

extern "C" PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
    long long now = MonoMs();

    for (int i = 0; i < g_count; i++)
    {
        FixedTimer *t = &g_timers[i];
        if (t->dead || t->next > now)
            continue;

        /* копия слота: коллбек может создать/убить таймеры, а массив - переехать */
        FixedTimer local = *t;
        t->next += (long long)t->interval;

        if (local.repeating && local.interval <= 0)
            local.dead = true;          /* защита от 0-мс вечного цикла */

        RunTimer(&local);

        if (local.dead)
        {
            int idx = FindById(local.id);
            if (idx >= 0)
            {
                g_timers[idx].dead = true;
                g_dirty = true;
            }
        }

        /* после лага не спамим коллбеками: дедлайн уже вперёд на интервал */
    }

    if (g_dirty)
        Compact();
}

/* --- компактация: убрать dead-записи --- */

static void Compact()
{
    int w = 0;
    for (int r = 0; r < g_count; r++)
    {
        if (!g_timers[r].dead)
        {
            if (w != r)
                g_timers[w] = g_timers[r];
            w++;
        }
    }
    g_count = w;
    g_dirty = false;
    if (g_count == 0 && g_timers != nullptr)
    {
        free(g_timers);
        g_timers = nullptr;
        g_capacity = 0;
    }
}
