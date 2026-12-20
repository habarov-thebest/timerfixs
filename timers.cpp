// ============================================================================
//  timers.cpp — минимальный плагин точных таймеров для SA-MP / open.mp
//
//  Без STL, без потоков, без include на стороне Pawn.
//  Коллбеки исполняются строго в основном потоке из ProcessTick.
//
//  Сборка Windows:
//    cl /LD /O1 /Os /GL /GR- /EHs-c- /MT /Fe:timers.dll timers.cpp amxplugin.cpp
//       /DWIN32 /I. /link /LTCG /def:timers.def /DEBUG:NONE /PDB:NONE
//       /OPT:REF /OPT:ICF /FILEALIGN:16
//
//  Сборка Linux:
//    g++ -m32 -shared -fPIC -Os -fno-exceptions -fno-rtti
//        -ffunction-sections -fdata-sections -o timers.so timers.cpp amxplugin.cpp
//        -DLINUX -static-libgcc -Wl,--gc-sections -I.
//
//  Ограничения: до 8 аргументов у SetTimerEx, имя паблика до 63 символов,
//  строковый аргумент до 31 символа. Форматы аргументов: i, d, f, b, s.
// ============================================================================

#include "plugincommon.h"
#include <string.h>
#include <stdlib.h>

#ifdef WIN32
  #include <windows.h>
#else
  #include <time.h>
#endif

// ---------------------------------------------------------------------------
//  Структура таймера. Всё состояние одного таймера — одна плоская запись,
//  никаких указателей наружу и вложенных объектов.
// ---------------------------------------------------------------------------
struct FixedTimer
{
    AMX*      amx;         // машина скрипта, создавшего таймер
    int       id;          // стабильный идентификатор (возвращается в Pawn)
    int       pubIdx;      // индекс паблика (ищем один раз при создании)
    long long interval;    // интервал, микросекунды
    long long next;        // абсолютный дедлайн, микросекунды
    bool      repeating;
    int       argc;        // число аргументов
    char      fmt[9];      // строка формата (макс. 8 символов)
    cell      vals[8];     // значения нестроковых аргументов (i, d, f, b)
    char      sargs[192];  // строковые аргументы подряд
    short     soff[8];     // смещение строки i в sargs
    short     slen[8];     // длина строки i
    int       sc;          // позиция записи в sargs
    char      name[64];    // имя паблика
};

// ---------------------------------------------------------------------------
//  Динамический массив таймеров. Рост: 64 -> 128 -> 256 ... (удвоение).
//  Никакого потолка на количество таймеров — ограничение только памятью.
// ---------------------------------------------------------------------------
static FixedTimer* g_timers   = nullptr;
static int         g_count    = 0;
static int         g_capacity = 0;
static int         g_nextId   = 1;

static void RemoveAt(int idx)
{
    g_timers[idx] = g_timers[g_count - 1];   // swap-remove: последний — на место убитого
    --g_count;
}

static bool EnsureCapacity()
{
    if (g_count < g_capacity) return true;
    int newCap = (g_capacity == 0) ? 64 : g_capacity * 2;
    FixedTimer* p = (FixedTimer*)realloc(g_timers, newCap * sizeof(FixedTimer));
    if (!p) return false;
    g_timers   = p;      // указатель меняем только при успехе — старые таймеры не теряем
    g_capacity = newCap;
    return true;
}

static void ReleaseAll()
{
    if (g_timers) free(g_timers);
    g_timers   = nullptr;
    g_count    = 0;
    g_capacity = 0;
}

// ---------------------------------------------------------------------------
//  Монотонное время, микросекунды от загрузки плагина.
//  Windows: QueryPerformanceCounter, Linux: clock_gettime(CLOCK_MONOTONIC).
// ---------------------------------------------------------------------------
static long long NowMicros()
{
    static long long base = -1;
    long long v;
#ifdef WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    v = (long long)((c.QuadPart * 1000000LL) / f.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    v = ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
#endif
    if (base < 0) base = v;
    return v - base;
}

// ---------------------------------------------------------------------------
//  Чтение pawn-строки (unpacked) в C-буфер.
// ---------------------------------------------------------------------------
static void ReadAmxString(AMX* amx, cell addr, char* out, int maxLen)
{
    out[0] = 0;
    if (!addr) return;
    cell* p = nullptr;
    if (amx_GetAddr(amx, addr, &p) != AMX_ERR_NONE) return;
    int i = 0;
    for (; i < maxLen - 1 && p[i]; ++i) out[i] = (char)p[i];
    out[i] = 0;
}

// ---------------------------------------------------------------------------
//  Общий обработчик SetTimer / SetTimerEx (сигнатуры совпадают).
//  params: 1 = имя паблика, 2 = интервал мс, 3 = повторять,
//          4 = формат, 5.. = аргументы
// ---------------------------------------------------------------------------
static cell Handle_SetTimer(AMX* amx, const cell* params)
{
    FixedTimer t;
    memset(&t, 0, sizeof(t));

    ReadAmxString(amx, params[1], t.name, sizeof(t.name));
    if (!t.name[0]) return 0;

    long long interval = (long long)params[2];
    if (interval < 0) interval = 0;
    t.interval  = interval;
    t.repeating = (params[3] != 0);
    t.amx       = amx;

    if (amx_FindPublic(amx, t.name, &t.pubIdx) != AMX_ERR_NONE) return 0;

    char fmt[9] = {0};
    ReadAmxString(amx, params[4], fmt, sizeof(fmt));

    t.argc = 0;
    for (const char* f = fmt; *f && t.argc < 8; ++f, ++t.argc)
    {
        t.fmt[t.argc] = *f;
        cell* a = nullptr;
        if (*f == 's')
        {
            amx_GetAddr(amx, params[5 + t.argc], &a);
            int off = t.sc;
            int len = 0;
            int avail = (int)sizeof(t.sargs) - off - 1;
            if (avail < 0) avail = 0;
            for (; len < avail && a[len]; ++len)
                t.sargs[off + len] = (char)a[len];
            t.sargs[off + len] = 0;
            t.soff[t.argc] = (short)off;
            t.slen[t.argc] = (short)len;
            t.sc = off + len + 1;
        }
        else // i, d, f, b, x — всё это cell (float уже в битовом представлении)
        {
            amx_GetAddr(amx, params[5 + t.argc], &a);
            t.vals[t.argc] = a ? *a : 0;
        }
    }

    if (!EnsureCapacity()) return 0;
    t.id   = g_nextId++;
    t.next = NowMicros() + t.interval;
    g_timers[g_count++] = t;
    return (cell)t.id;
}

static cell AMX_NATIVE_CALL Hook_SetTimer(AMX* amx, const cell* params)
{
    return Handle_SetTimer(amx, params);
}

static cell AMX_NATIVE_CALL Hook_SetTimerEx(AMX* amx, const cell* params)
{
    return Handle_SetTimer(amx, params);
}

static cell AMX_NATIVE_CALL Hook_KillTimer(AMX*, const cell* params)
{
    int id = (int)params[1];
    if (id <= 0) return 0;
    for (int i = 0; i < g_count; ++i)
        if (g_timers[i].id == id) { RemoveAt(i); return 1; }
    return 0;
}

// Монотонная замена GetTickCount: переполнение cell отодвигается на весь аптайм
static cell AMX_NATIVE_CALL Hook_GetTickCount(AMX*, const cell*)
{
    return (cell)(NowMicros() / 1000);
}

// ---------------------------------------------------------------------------
//  Исполнение коллбека. Аргументы пушатся в обратном порядке (требование AMX),
//  строки освобождаются из heap-машины после вызова.
// ---------------------------------------------------------------------------
static void ExecuteTimer(const FixedTimer* t)
{
    if (t->argc == 0)
    {
        amx_Exec(t->amx, nullptr, t->pubIdx);
        return;
    }
    cell addrs[8];
    int  released = 0;
    for (int i = t->argc - 1; i >= 0; --i)
    {
        if (t->fmt[i] == 's')
        {
            cell addr = 0;
            amx_PushString(t->amx, &addr, nullptr, t->sargs + t->soff[i], t->slen[i], 0);
            addrs[released++] = addr;
        }
        else
            amx_Push(t->amx, t->vals[i]);
    }
    cell ret;
    amx_Exec(t->amx, &ret, t->pubIdx);
    while (released > 0) amx_Release(t->amx, addrs[--released]);
}

// ---------------------------------------------------------------------------
//  ProcessTick: сердце плагина. Один проход по массиву за тик основного потока.
//  Коллбек может убить любой таймер, включая себя — цикл устойчив к этому.
// ---------------------------------------------------------------------------
PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
    if (g_count == 0) return;
    long long now = NowMicros();
    int i = 0;
    while (i < g_count)
    {
        if (g_timers[i].next > now) { ++i; continue; }

        FixedTimer cur = g_timers[i];   // копия: массив может перевыделиться внутри коллбека

        if (cur.repeating && cur.interval > 0)
        {
            g_timers[i].next += g_timers[i].interval;          // абсолютная сетка — без дрейфа
            if (g_timers[i].next <= now)                        // при сильном лаге не догоняем
                g_timers[i].next = now + g_timers[i].interval;  // пачкой — не более 1 вызова за тик
            ExecuteTimer(&cur);
            if (!(i < g_count && g_timers[i].id == cur.id)) ++i; // слот занял другой таймер
        }
        else
        {
            RemoveAt(i);                 // одноразовый: убираем ДО исполнения
            ExecuteTimer(&cur);
            // не ++i: в слот i мог переехать ещё не обработанный таймер
        }
    }
}

// ---------------------------------------------------------------------------
//  Стандартные экспорты плагина
// ---------------------------------------------------------------------------
PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
    return SUPPORTS_VERSION | SUPPORTS_AMX_NATIVES | SUPPORTS_PROCESS_TICK;
}

static AMX_NATIVE_INFO g_natives[] =
{
    {"SetTimer",     Hook_SetTimer},
    {"SetTimerEx",   Hook_SetTimerEx},
    {"KillTimer",    Hook_KillTimer},
    {"GetTickCount", Hook_GetTickCount},
    {nullptr,        nullptr}
};

PLUGIN_EXPORT bool PLUGIN_CALL Load(void** ppData)
{
    pAMXFunctions = ppData[PLUGIN_DATA_AMX_EXPORTS];
    return true;
}

PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
    ReleaseAll();
}

PLUGIN_EXPORT int PLUGIN_CALL AmxLoad(AMX* amx)
{
    return amx_Register(amx, g_natives, -1);
}

PLUGIN_EXPORT int PLUGIN_CALL AmxUnload(AMX* amx)
{
    int i = 0;
    while (i < g_count)
    {
        if (g_timers[i].amx == amx) RemoveAt(i);  // убираем только таймеры этого скрипта
        else ++i;
    }
    if (g_count == 0) ReleaseAll();               // массив пуст — возвращаем память системе
    return AMX_ERR_NONE;
}
