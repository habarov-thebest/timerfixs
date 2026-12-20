// timers.cpp — минимальный плагин точных таймеров для SA-MP / open.mp
// Без STL, без потоков, без инклудов на стороне Pawn.
// Перехватывает SetTimer / SetTimerEx / KillTimer / GetTickCount.
#include "plugincommon.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <string.h>
#include <stdlib.h>
#include <time.h>

// ----- конфигурация -----
#define NAME_LEN   64    // макс. длина имени паблика
#define STR_LEN    32    // макс. длина одного строкового аргумента
#define STR_BUDGET 192   // суммарный бюджет строк на таймер
#define MAX_ARGS   8     // макс. число аргументов

// ----- структура таймера -----
struct FixedTimer
{
    unsigned int    id;      // стабильный ID (не меняется при сдвигах массива)
    AMX*            amx;
    char            name[NAME_LEN];
    int             publicIndex;
    unsigned int    interval;         // мс
    unsigned long long next;          // абсолютная точка срабатывания (MonoMs)
    bool            repeating;
    bool            dead;
    int             argc;
    unsigned char   types[MAX_ARGS];  // 'i' | 'f' | 's'
    cell            vals[MAX_ARGS];
    char            strs[STR_BUDGET]; // буфер строк, слитно
    int             soff[MAX_ARGS];   // смещение строки в strs
    int             slen[MAX_ARGS];   // длина строки
};

// ----- глобальное состояние -----
static FixedTimer*   g_timers   = nullptr;
static int           g_count    = 0;
static int           g_capacity = 0;
static unsigned int  g_nextId   = 1;

// ----- монотонное время -----
static unsigned long long MonoMs()
{
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    static LARGE_INTEGER base = {0};
    LARGE_INTEGER now;
    if (freq.QuadPart == 0)
    {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&base);
    }
    QueryPerformanceCounter(&now);
    return (unsigned long long)((now.QuadPart - base.QuadPart) * 1000ULL / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL;
#endif
}

// ----- динамический массив (без STL) -----
static bool EnsureCapacity()
{
    if (g_count < g_capacity) return true;
    int newCap = (g_capacity == 0) ? 64 : g_capacity * 2;
    FixedTimer* p = (FixedTimer*)realloc(g_timers, (size_t)newCap * sizeof(FixedTimer));
    if (!p) return false;
    g_timers = p;            // указатель меняется только при успехе
    g_capacity = newCap;
    return true;
}

static FixedTimer* FindById(unsigned int id)
{
    for (int i = 0; i < g_count; ++i)
        if (g_timers[i].id == id) return &g_timers[i];
    return nullptr;
}

// ----- создание таймера -----
static cell MakeTimer(AMX* amx, const char* name, cell intervalCell, cell repeatCell,
                      const char* fmt, const cell* params, int argStart, int argMax)
{
    int pubIndex = 0;
    if (amx_FindPublic(amx, name, &pubIndex) != AMX_ERR_NONE) return 0;

    if (intervalCell < 0) intervalCell = 0;
    if (!EnsureCapacity()) return 0;

    FixedTimer* t = &g_timers[g_count];
    memset(t, 0, sizeof(FixedTimer));
    t->id          = g_nextId++;
    t->amx         = amx;
    t->publicIndex = pubIndex;
    t->interval    = (unsigned int)intervalCell;
    t->next        = MonoMs() + t->interval;
    t->repeating   = (repeatCell != 0) && (intervalCell > 0); // интервал 0 => one-shot
    t->strs[0]     = '\0';

    int strTotal = 0;
    for (int k = 0; k < argMax; ++k)
    {
        char c = fmt[k];
        if (c == '\0' || k >= MAX_ARGS) break;

        cell* a = nullptr;
        if (amx_GetAddr(amx, params[argStart + k], &a) != AMX_ERR_NONE) return 0;

        if (c == 's' || c == 'S')
        {
            int len = 0;
            amx_StrLen(a, &len);
            if (len < 0) len = 0;
            if (len > STR_LEN) len = STR_LEN;
            if (strTotal + len + 1 > STR_BUDGET) return 0; // не влезло — честный отказ
            amx_GetString(t->strs + strTotal, a, 0, (size_t)len + 1);
            (t->strs + strTotal)[len] = '\0';
            t->soff[t->argc] = strTotal;
            t->slen[t->argc] = len;
            t->types[t->argc] = 's';
            strTotal += len + 1;
            ++t->argc;
        }
        else if (c == 'i' || c == 'd' || c == 'b' || c == 'f' || c == 'F')
        {
            t->types[t->argc] = (c == 'f' || c == 'F') ? 'f' : 'i';
            t->vals[t->argc]  = *a;
            ++t->argc;
        }
        else break; // неизвестный спецификатор — прекращаем разбор
    }

    cell newId = (cell)t->id;
    return newId; // идентификатор нового таймера
}

static void RunTimer(FixedTimer* cur)
{
    cell addrs[MAX_ARGS];
    cell firstAllot = 0;
    bool haveAllot  = false;

    // 1) аллоцируем строки (до любого push — чтобы не остаться с рваным стеком)
    for (int k = 0; k < cur->argc; ++k)
    {
        if (cur->types[k] != 's') { addrs[k] = cur->vals[k]; continue; }
        cell amxAddr = 0; cell* phys = nullptr;
        if (amx_Allot(cur->amx, cur->slen[k] + 1, &amxAddr, &phys) != AMX_ERR_NONE)
        {
            if (haveAllot) amx_Release(cur->amx, firstAllot);
            return;
        }
        amx_SetString(phys, cur->strs + cur->soff[k], 0, 0, (size_t)cur->slen[k]);
        if (!haveAllot) { firstAllot = amxAddr; haveAllot = true; }
        addrs[k] = amxAddr;
    }

    // 2) пушим аргументы в обратном порядке (первый параметр — последним)
    for (int k = cur->argc - 1; k >= 0; --k)
        amx_Push(cur->amx, addrs[k]);

    cell ret = 0;
    amx_Exec(cur->amx, &ret, cur->publicIndex);

    if (haveAllot) amx_Release(cur->amx, firstAllot);
}

// ----- нативы-перехватчики -----
static cell AMX_NATIVE_CALL Hook_SetTimer(AMX* amx, const cell* params)
{
    if ((int)params[0] < (int)(sizeof(cell) * 3)) return 0;

    char name[NAME_LEN]; cell* a = nullptr;
    if (amx_GetAddr(amx, params[1], &a) != AMX_ERR_NONE) return 0;
    if (amx_GetString(name, a, 0, NAME_LEN) != AMX_ERR_NONE) return 0;
    name[NAME_LEN - 1] = '\0';

    cell* pi = nullptr; cell* pr = nullptr;
    if (amx_GetAddr(amx, params[2], &pi) != AMX_ERR_NONE) return 0;
    if (amx_GetAddr(amx, params[3], &pr) != AMX_ERR_NONE) return 0;

    const char* emptyFmt = "";
    return MakeTimer(amx, name, *pi, *pr, emptyFmt, params, 4, 0);
}

static cell AMX_NATIVE_CALL Hook_SetTimerEx(AMX* amx, const cell* params)
{
    if ((int)params[0] < (int)(sizeof(cell) * 4)) return 0;

    char name[NAME_LEN]; char fmt[16]; cell* a = nullptr;
    if (amx_GetAddr(amx, params[1], &a) != AMX_ERR_NONE) return 0;
    if (amx_GetString(name, a, 0, NAME_LEN) != AMX_ERR_NONE) return 0;
    name[NAME_LEN - 1] = '\0';

    if (amx_GetAddr(amx, params[4], &a) != AMX_ERR_NONE) return 0;
    if (amx_GetString(fmt, a, 0, sizeof(fmt)) != AMX_ERR_NONE) return 0;
    fmt[sizeof(fmt) - 1] = '\0';

    cell* pi = nullptr; cell* pr = nullptr;
    if (amx_GetAddr(amx, params[2], &pi) != AMX_ERR_NONE) return 0;
    if (amx_GetAddr(amx, params[3], &pr) != AMX_ERR_NONE) return 0;

    int argMax = (int)params[0] / (int)sizeof(cell) - 4;
    return MakeTimer(amx, name, *pi, *pr, fmt, params, 5, argMax);
}

static cell AMX_NATIVE_CALL Hook_KillTimer(AMX* amx, const cell* params)
{
    (void)amx;
    if ((int)params[0] < (int)sizeof(cell)) return 0;
    cell* pid = nullptr;
    if (amx_GetAddr(amx, params[1], &pid) != AMX_ERR_NONE) return 0;
    unsigned int id = (unsigned int)*pid;
    FixedTimer* t = FindById(id);
    if (t) t->dead = true;  // компактация произойдёт в ближайшем ProcessTick
    return 1;
}

static cell AMX_NATIVE_CALL Hook_GetTickCount(AMX* amx, const cell* params)
{
    (void)amx; (void)params;
    return (cell)MonoMs(); // монотонное время вместо системного
}

static AMX_NATIVE_INFO g_hooks[] =
{
    { "SetTimer",     Hook_SetTimer     },
    { "SetTimerEx",   Hook_SetTimerEx   },
    { "KillTimer",    Hook_KillTimer    },
    { "GetTickCount", Hook_GetTickCount },
    { nullptr,        nullptr           }
};

// ----- экспорты плагина -----
extern "C" PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
    return SUPPORTS_VERSION | SUPPORTS_AMX_NATIVES | SUPPORTS_PROCESS_TICK;
}

extern "C" PLUGIN_EXPORT bool PLUGIN_CALL Load(void** ppData)
{
    pAMXFunctions = ppData[PLUGIN_DATA_AMX_EXPORTS];
    g_timers = nullptr; g_count = 0; g_capacity = 0; g_nextId = 1;
    return true;
}

extern "C" PLUGIN_EXPORT void PLUGIN_CALL Unload(void)
{
    free(g_timers);
    g_timers = nullptr; g_count = 0; g_capacity = 0;
}

extern "C" PLUGIN_EXPORT int PLUGIN_CALL AmxLoad(AMX* amx)
{
    return amx_Register(amx, g_hooks, -1);
}

extern "C" PLUGIN_EXPORT void PLUGIN_CALL AmxUnload(AMX* amx)
{
    int w = 0;
    for (int r = 0; r < g_count; ++r)
        if (g_timers[r].amx != amx) g_timers[w++] = g_timers[r];
    g_count = w;
    if (g_count == 0 && g_capacity > 0)
    {
        free(g_timers);
        g_timers = nullptr; g_capacity = 0;
    }
}

extern "C" PLUGIN_EXPORT bool PLUGIN_CALL ProcessTick(void)
{
    unsigned long long now = MonoMs();

    for (int i = 0; i < g_count; ++i)
    {
        if (g_timers[i].dead || now < g_timers[i].next) continue;

        FixedTimer cur = g_timers[i]; // копия: массив может переехать во время exec
        RunTimer(&cur);

        FixedTimer* slot = FindById(cur.id); // ищем заново: коллбек мог всё поменять
        if (!slot || slot->dead) continue;   // убит изнутри — не перескидываем
        if (cur.repeating)
        {
            unsigned long long next = now + cur.interval;
            if (next <= now) next = now + 1;
            slot->next = next;               // от текущего "сейчас" — без серийного догоняния
        }
        else
        {
            slot->dead = true;
        }
    }

    // компактация: выкидываем мёртвые слоты
    int w = 0;
    for (int r = 0; r < g_count; ++r)
        if (!g_timers[r].dead) g_timers[w++] = g_timers[r];
    g_count = w;

    return true;
}
