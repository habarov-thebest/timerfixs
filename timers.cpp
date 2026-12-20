// timers.cpp
// Minimal dynamic timers plugin for SA-MP / open.mp (legacy plugin).
// Overloads SetTimer, SetTimerEx, KillTimer and GetTickCount.
// No STL, no threads, no Pawn include required.
// Callbacks run on the main thread from ProcessTick.
// Timer count is unlimited: array grows via realloc with doubling.

#include "plugincommon.h"

#include <string.h>
#include <stdlib.h>

#if defined(WIN32) || defined(_WIN32)
#include <windows.h>
#else
#include <time.h>
#endif

// ---------------- config ----------------
#define NAME_LEN 64
#define STR_LEN 32
#define MAX_ARGS 8
#define INIT_CAP 64

// ---------------- monotonic clock ----------------
static unsigned int MonoMs()
{
#if defined(WIN32) || defined(_WIN32)
    static LARGE_INTEGER freq;
    static LARGE_INTEGER start;
    if (freq.QuadPart == 0)
    {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (unsigned int)((now.QuadPart - start.QuadPart) * 1000 / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned int)((unsigned long long)ts.tv_sec * 1000ULL
                          + (unsigned long long)(ts.tv_nsec / 1000000ULL));
#endif
}

// ---------------- storage: dynamic array, no STL ----------------
struct FixedTimer
{
    int id;
    AMX *amx;
    int pub;
    unsigned int interval;
    unsigned int next;
    bool repeating;
    bool dead;
    int argc;
    char name[NAME_LEN];
    char fmts[MAX_ARGS];
    cell vals[MAX_ARGS];
    char strs[MAX_ARGS][STR_LEN];
};

static FixedTimer *g_timers = 0;
static int g_count = 0;
static int g_cap = 0;
static int g_nextId = 1;
static bool g_dirty = false;

static bool EnsureCapacity()
{
    if (g_count < g_cap) return true;
    int nc = g_cap > 0 ? g_cap * 2 : INIT_CAP;
    FixedTimer *p = (FixedTimer *)realloc(g_timers, (size_t)nc * sizeof(FixedTimer));
    if (!p) return false;
    g_timers = p;
    g_cap = nc;
    return true;
}

static int FindIndexById(int id)
{
    for (int i = 0; i < g_count; i++)
        if (g_timers[i].id == id && !g_timers[i].dead) return i;
    return -1;
}

static void Compact()
{
    int j = 0;
    for (int i = 0; i < g_count; i++)
    {
        if (!g_timers[i].dead)
        {
            if (j != i) g_timers[j] = g_timers[i];
            j++;
        }
    }
    g_count = j;
    g_dirty = false;
}

// ---------------- AMX helpers ----------------
static bool ReadString(AMX *amx, cell addr, char *out, int outlen)
{
    cell *p = 0;
    if (amx_GetAddr(amx, addr, &p) != 0) return false;
    int len = 0;
    if (amx_StrLen(p, &len) != 0) return false;
    if (len < 0) len = 0;
    if (len > outlen - 1) len = outlen - 1;
    for (int i = 0; i < len; i++) out[i] = (char)p[i];
    out[len] = 0;
    return true;
}

// ---------------- timer creation ----------------
static int MakeTimer(AMX *amx, cell nameAddr, cell interval, cell repeat,
                     cell fmtAddr, const cell *varArgs, int nvar)
{
    if (!EnsureCapacity()) return 0;

    FixedTimer t;
    memset(&t, 0, sizeof(t));
    if (!ReadString(amx, nameAddr, t.name, NAME_LEN)) return 0;

    int iv = (int)interval;
    if (iv < 0) iv = 0;
    t.interval = (unsigned int)iv;
    t.repeating = (repeat != 0) && (iv > 0);

    char fmt[NAME_LEN];
    fmt[0] = 0;
    if (fmtAddr != 0 && nvar > 0)
    {
        if (!ReadString(amx, fmtAddr, fmt, NAME_LEN)) fmt[0] = 0;
        if ((int)strlen(fmt) > MAX_ARGS) return 0; // too many args in format
    }

    for (int i = 0; fmt[i] != 0 && i < MAX_ARGS; i++)
    {
        char f = fmt[i];
        if (f == 'a' || f == 'A' || f == 'v' || f == 'V') return 0; // arrays not supported
        if (i >= nvar) return 0;
        t.fmts[i] = f;
        if (f == 's' || f == 'S')
        {
            if (!ReadString(amx, varArgs[i], t.strs[i], STR_LEN)) t.strs[i][0] = 0;
        }
        else
        {
            cell *p = 0;
            if (amx_GetAddr(amx, varArgs[i], &p) == 0 && p != 0) t.vals[i] = *p;
        }
        t.argc = i + 1;
    }

    t.amx = amx;
    t.pub = -1;
    if (amx_FindPublic(amx, t.name, &t.pub) != 0) t.pub = -1;

    t.id = g_nextId++;
    t.next = MonoMs() + t.interval;
    g_timers[g_count++] = t;
    return t.id;
}

// ---------------- natives: drop-in overloads ----------------
static cell AMX_NATIVE_CALL n_SetTimer(AMX *amx, cell *params)
{
    if ((int)params[0] / (int)sizeof(cell) < 3) return 0;
    return MakeTimer(amx, params[1], params[2], params[3], 0, 0, 0);
}

static cell AMX_NATIVE_CALL n_SetTimerEx(AMX *amx, cell *params)
{
    int nargs = (int)params[0] / (int)sizeof(cell);
    if (nargs < 4) return 0;
    return MakeTimer(amx, params[1], params[2], params[3], params[4], &params[5], nargs - 4);
}

static cell AMX_NATIVE_CALL n_KillTimer(AMX *amx, cell *params)
{
    (void)amx;
    int idx = FindIndexById((int)params[1]);
    if (idx < 0) return 0;
    g_timers[idx].dead = true;
    g_dirty = true;
    return 1;
}

static cell AMX_NATIVE_CALL n_GetTickCount(AMX *amx, cell *params)
{
    (void)amx;
    (void)params;
    return (cell)MonoMs();
}

// ---------------- execution ----------------
static bool RunTimer(FixedTimer *t)
{
    int pub = t->pub;
    if (pub < 0)
    {
        if (amx_FindPublic(t->amx, t->name, &pub) != 0) return false;
        t->pub = pub;
    }

    cell addrs[MAX_ARGS];
    int na = 0;
    for (int i = t->argc - 1; i >= 0; i--)
    {
        if (t->fmts[i] == 's' || t->fmts[i] == 'S')
        {
            cell amxAddr = 0;
            cell *phys = 0;
            int len = (int)strlen(t->strs[i]) + 1;
            if (amx_Allot(t->amx, len, &amxAddr, &phys) != 0 || phys == 0)
            {
                for (int k = 0; k < na; k++) amx_Release(t->amx, addrs[k]);
                return false;
            }
            amx_SetString(phys, t->strs[i], 0, 0, (size_t)len);
            addrs[na++] = amxAddr;
            amx_Push(t->amx, amxAddr);
        }
        else
        {
            amx_Push(t->amx, t->vals[i]);
        }
    }

    cell ret = 0;
    int err = amx_Exec(t->amx, &ret, pub);
    for (int k = na - 1; k >= 0; k--) amx_Release(t->amx, addrs[k]);
    return err == 0;
}

// ---------------- export: ProcessTick ----------------
PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
    if (g_count <= 0) return;
    unsigned int now = MonoMs();
    for (int i = 0; i < g_count; i++)
    {
        if (g_timers[i].dead) continue;
        if ((int)(now - g_timers[i].next) < 0) continue;

        FixedTimer t = g_timers[i]; // copy survives realloc inside callbacks
        if (!RunTimer(&t)) t.dead = true; // public missing or exec error -> drop
        else if (t.repeating)
        {
            unsigned int nn = t.next + t.interval;
            if ((int)(now - nn) > (int)t.interval) nn = now + t.interval; // anti catch-up
            t.next = nn;
        }
        else t.dead = true;

        int idx = FindIndexById(t.id);
        if (idx >= 0)
        {
            if (!g_timers[idx].dead) g_timers[idx] = t;
            if (t.dead) g_dirty = true;
        }
    }
    if (g_dirty) Compact();
}

// ---------------- plugin exports ----------------
typedef void (*logprintf_t)(const char *format, ...);
static logprintf_t logprintf = 0;

static AMX_NATIVE_INFO g_hooks[5] =
{
    { "SetTimer",     (AMX_NATIVE)n_SetTimer     },
    { "SetTimerEx",   (AMX_NATIVE)n_SetTimerEx   },
    { "KillTimer",    (AMX_NATIVE)n_KillTimer    },
    { "GetTickCount", (AMX_NATIVE)n_GetTickCount },
    { 0, 0 }
};

extern void *pAMXFunctions;

PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
    return SUPPORTS_VERSION | SUPPORTS_AMX_NATIVES | SUPPORTS_PROCESS_TICK;
}

PLUGIN_EXPORT bool PLUGIN_CALL Load(void **ppData)
{
    pAMXFunctions = ppData[PLUGIN_DATA_AMX_EXPORTS];
    logprintf = (logprintf_t)ppData[PLUGIN_DATA_LOGPRINTF];
    if (pAMXFunctions == 0) return false;
    if (logprintf != 0) logprintf("timers plugin loaded (dynamic, no STL, no threads)");
    return true;
}

PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
    if (g_timers != 0) free(g_timers);
    g_timers = 0;
    g_count = 0;
    g_cap = 0;
}

PLUGIN_EXPORT int PLUGIN_CALL AmxLoad(AMX *amx)
{
    return amx_Register(amx, g_hooks, -1);
}

PLUGIN_EXPORT int PLUGIN_CALL AmxUnload(AMX *amx)
{
    bool found = false;
    for (int i = 0; i < g_count; i++)
        if (g_timers[i].amx == amx) { g_timers[i].dead = true; found = true; }
    if (found) Compact();
    if (g_count == 0 && g_timers != 0)
    {
        free(g_timers);
        g_timers = 0;
        g_cap = 0;
    }
    return AMX_ERR_NONE;
}
