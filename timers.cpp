// ============================================================
//  timers.cpp — минимальные динамические таймеры для SA-MP/open.mp
//  Drop-in перехват SetTimer / SetTimerEx / KillTimer / GetTickCount.
//  Без STL, без потоков, без кучи в горячем пути:
//  коллбеки исполняются строго в основном потоке из ProcessTick.
//
//  Сборка (Windows, x86):
//    cl /LD /O1 /Os /GL /GR- /EHs-c- /MT /Fe:timers.dll timers.cpp amxplugin.cpp
//       /DWIN32 /I. /link /LTCG /def:timers.def /DEBUG:NONE /PDB:NONE
//       /OPT:REF /OPT:ICF /FILEALIGN:16
//  Сборка (Linux):
//    g++ -m32 -shared -fPIC -Os -fno-exceptions -fno-rtti
//        -ffunction-sections -fdata-sections -o timers.so timers.cpp amxplugin.cpp
//        -DLINUX -static-libgcc -Wl,--gc-sections -I.
// ============================================================

#include "plugincommon.h"
#include <string.h>
#include <stdlib.h>
#include <time.h>

#if defined(_WIN32)
  #define TG_WINDOWS 1
  #include <windows.h>
#endif

// ---------------- конфигурация ----------------
#define TG_MAX_ARGS    8     // максимум аргументов в SetTimerEx
#define TG_STR_TOTAL   192   // суммарный бюджет строк-аргументов, байт
#define TG_NAME_LEN    64    // максимум длины имени паблика

// ---------------- слот таймера ----------------
struct FixedTimer
{
    int                id;        // стабильный ID таймера (то, что вернул SetTimer)
    AMX*               amx;       // машина-владелец
    int                pubIndex;  // кэшированный индекс паблика
    unsigned long long interval;  // интервал, мс
    unsigned long long next;      // абсолютный дедлайн на монотонной сетке
    int                repeating; // 1 = повторять
    int                dead;      // помечен к удалению (убирается в конце тика)
    int                argc;      // число аргументов
    char               fmt[TG_MAX_ARGS + 2];  // формат SetTimerEx + запас для детекта переполнения
    int                soff[TG_MAX_ARGS];     // смещения строк в strings[]
    cell               vals[TG_MAX_ARGS];     // нестроковые аргументы
    char               strings[TG_STR_TOTAL]; // текст строк-аргументов
};

static FixedTimer* g_timers   = 0;
static int         g_count    = 0;
static int         g_capacity = 0;
static int         g_nextId   = 0;

// ---------------- время ----------------
static unsigned long long NowMs()
{
#if defined(TG_WINDOWS)
    static long long freq = 0;
    if (freq == 0)
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
    }
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (unsigned long long)(c.QuadPart * 1000ULL) / (unsigned long long)freq;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL;
#endif
}

// ---------------- динамический массив ----------------
static int EnsureCapacity()
{
    if (g_count < g_capacity) return 1;
    int newCap = (g_capacity == 0) ? 64 : g_capacity * 2;
    FixedTimer* p = (FixedTimer*)realloc(g_timers, (size_t)newCap * sizeof(FixedTimer));
    if (p == 0) return 0;              // память кончилась — таймер не создаём
    g_timers   = p;                    // указатель меняем только при успехе
    g_capacity = newCap;
    return 1;
}

// ---------------- чтение Pawn-строки (unpacked) ----------------
static int ReadAmxString(AMX* amx, cell addr, char* out, int maxLen)
{
    out[0] = 0;
    if (maxLen <= 0) return 0;
    cell* p = 0;
    if (amx_GetAddr(amx, addr, &p) != AMX_ERR_NONE) return 0;
    int n = 0;
    while (n < maxLen - 1 && p[n] != 0)
    {
        out[n] = (char)p[n];
        n++;
    }
    out[n] = 0;
    return n;
}

// ---------------- создание слота ----------------
static FixedTimer* NewSlot(AMX* amx, const char* name, unsigned long long interval, int repeating)
{
    int pubIndex = 0;
    if (amx_FindPublic(amx, name, &pubIndex) != AMX_ERR_NONE) return 0;

    unsigned long long itv = interval;
    if ((cell)interval < 0) itv = 0;                 // защита от отрицательного интервала
    if (itv == 0 && repeating) repeating = 0;        // 0-мс повторяемый цикл превращаем в one-shot

    if (EnsureCapacity() == 0) return 0;

    FixedTimer* t = &g_timers[g_count++];
    memset(t, 0, sizeof(FixedTimer));
    t->id        = ++g_nextId;
    t->amx       = amx;
    t->pubIndex  = pubIndex;
    t->interval  = itv;
    t->next      = NowMs() + itv;
    t->repeating = repeating ? 1 : 0;
    return t;
}

// ---------------- перехваченные нативы ----------------
static cell AMX_NATIVE_CALL nat_SetTimer(AMX* amx, cell* params)
{
    char name[TG_NAME_LEN];
    ReadAmxString(amx, params[1], name, sizeof(name));
    FixedTimer* t = NewSlot(amx, name, (unsigned long long)params[2], (int)params[3]);
    return t ? (cell)t->id : 0;
}

static cell AMX_NATIVE_CALL nat_SetTimerEx(AMX* amx, cell* params)
{
    char name[TG_NAME_LEN];
    char fmt[TG_MAX_ARGS + 2];
    ReadAmxString(amx, params[1], name, sizeof(name));
    ReadAmxString(amx, params[4], fmt, sizeof(fmt));

    int argc = (int)strlen(fmt);
    if (argc > TG_MAX_ARGS) return 0;    // слишком много аргументов — честно отказываемся

    FixedTimer* t = NewSlot(amx, name, (unsigned long long)params[2], (int)params[3]);
    if (t == 0) return 0;

    t->argc = argc;
    memcpy(t->fmt, fmt, (size_t)argc);
    int soff = 0;
    for (int i = 0; i < argc; i++)
    {
        if (fmt[i] == 's')
        {
            int left = (int)sizeof(t->strings) - soff;
            int n = ReadAmxString(amx, params[5 + i], t->strings + soff, left);
            t->soff[i] = soff;
            soff += n + 1;               // строка длиннее бюджета — обрежется, краша не будет
        }
        else
        {
            t->vals[i] = params[5 + i];
        }
    }
    return (cell)t->id;
}

static cell AMX_NATIVE_CALL nat_KillTimer(AMX* amx, cell* params)
{
    int id = (int)params[1];
    for (int i = 0; i < g_count; i++)
    {
        if (g_timers[i].id == id)
        {
            g_timers[i].dead = 1;        // отложенное удаление: безопасно изнутри коллбека
            break;
        }
    }
    return 1;
}

static cell AMX_NATIVE_CALL nat_GetTickCount(AMX* amx, cell* params)
{
    (void)amx; (void)params;
    return (cell)NowMs();                // монотонное время: нет переполнения cell
}

// ---------------- исполнение коллбека ----------------
static int ExecTimer(const FixedTimer* t)
{
    cell firstAllot = 0;
    for (int a = t->argc - 1; a >= 0; a--)
    {
        if (t->fmt[a] == 's')
        {
            const char* s = t->strings + t->soff[a];
            int len = (int)strlen(s) + 1;
            cell addr  = 0;
            cell* phys = 0;
            if (amx_Allot(t->amx, (cell)len, &addr, &phys) != AMX_ERR_NONE)
            {
                if (firstAllot) amx_Release(t->amx, firstAllot);
                return -1;               // не хватило кучи AMX — вызов не выполняем
            }
            amx_SetString(phys, s, 0, 0, (size_t)len);
            amx_Push(t->amx, addr);
            if (firstAllot == 0) firstAllot = addr;
        }
        else
        {
            amx_Push(t->amx, t->vals[a]);
        }
    }
    cell ret = 0;
    int err = amx_Exec(t->amx, &ret, t->pubIndex);
    if (firstAllot) amx_Release(t->amx, firstAllot);
    return err;
}

// ---------------- экспорты плагина ----------------
static AMX_NATIVE_INFO g_natives[] =
{
    { "SetTimer",     nat_SetTimer     },
    { "SetTimerEx",   nat_SetTimerEx   },
    { "KillTimer",    nat_KillTimer    },
    { "GetTickCount", nat_GetTickCount },
    { 0,              0                }
};

PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
    return SUPPORTS_VERSION | SUPPORTS_PROCESS_TICK;
}

PLUGIN_EXPORT bool PLUGIN_CALL Load(void** ppData)
{
    pAMXFunctions = ppData[PLUGIN_DATA_AMX_EXPORTS];
    return true;
}

PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
    free(g_timers);
    g_timers   = 0;
    g_count    = 0;
    g_capacity = 0;
}

PLUGIN_EXPORT bool PLUGIN_CALL AmxLoad(AMX* amx)
{
    return amx_Register(amx, g_natives, -1) == AMX_ERR_NONE;
}

PLUGIN_EXPORT void PLUGIN_CALL AmxUnload(AMX* amx)
{
    int w = 0;
    for (int r = 0; r < g_count; r++)
        if (g_timers[r].amx != amx) g_timers[w++] = g_timers[r];
    g_count = w;
    if (g_count == 0 && g_timers)        // массив пуст — освобождаем целиком
    {
        free(g_timers);
        g_timers   = 0;
        g_capacity = 0;
    }
}

PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
    if (g_count == 0) return;
    unsigned long long now = NowMs();

    for (int i = 0; i < g_count; i++)
    {
        FixedTimer copy = g_timers[i];   // копия: коллбек может расти массив/убить таймер
        if (copy.dead) continue;
        if (now < copy.next) continue;

        if (copy.repeating)
        {
            g_timers[i].next = copy.next + copy.interval;      // абсолютная сетка: без дрейфа
            if (g_timers[i].next <= now)                       // защита от серийного догоняния
                g_timers[i].next = now + copy.interval;
        }
        else
        {
            g_timers[i].dead = 1;
        }
        ExecTimer(&copy);
    }

    int w = 0;
    for (int r = 0; r < g_count; r++)    // компактация: убираем помеченные dead
        if (g_timers[r].dead == 0) g_timers[w++] = g_timers[r];
    g_count = w;
}
