/*
 * timers.cpp — плагин динамических таймеров для SA-MP / open.mp
 *
 * Полностью самодостаточный файл: НЕ включает plugincommon.h и вообще
 * ничего из SDK. Все нужные типы и объявления AMX-API объявлены здесь,
 * реализация amx_* функций линкуется из amxplugin.cpp (как и раньше).
 *
 * Сборка (Windows):
 *   cl /LD /O1 /Os /GL /GR- /EHs-c- /MT /Fe:timers.dll timers.cpp amxplugin.cpp
 *      /DWIN32 /link /LTCG /def:timers.def /DEBUG:NONE /PDB:NONE
 *      /OPT:REF /OPT:ICF /FILEALIGN:16
 *
 * Сборка (Linux, x86):
 *   g++ -m32 -shared -fPIC -Os -fno-exceptions -fno-rtti -ffunction-sections
 *       -fdata-sections -o timers.so timers.cpp amxplugin.cpp -DLINUX
 *       -static-libgcc -Wl,--gc-sections
 *
 * Без STL, без потоков. Коллбеки исполняются в основном потоке из ProcessTick.
 */

#include <string.h>
#include <stdlib.h>
#include <time.h>

#if defined(_WIN32)
  #include <windows.h>
#else
  #include <sys/time.h>
#endif

/* ------------------------------------------------------------------ */
/* Типы AMX — объявлены локально, идентичны SDK                       */
/* ------------------------------------------------------------------ */

typedef int cell;

typedef struct tagAMX AMX;

#define AMX_NATIVE_CALL
typedef int (AMX_NATIVE_CALL *AMX_NATIVE)(AMX *amx, cell *params);

typedef struct tagAMX_NATIVE_INFO {
  const char *name;
  AMX_NATIVE func;
} AMX_NATIVE_INFO;

#define AMX_ERR_NONE 0

/* Реализации этих функций находятся в amxplugin.cpp (SDK).
 * Сигнатуры совпадают с amx.h из SDK — линковка пройдёт без конфликтов. */
extern "C" {

int amx_Register(AMX *amx, const AMX_NATIVE_INFO *nativelist, int number);
int amx_Exec(AMX *amx, cell *retval, int index);
int amx_FindPublic(AMX *amx, const char *name, int *index);
int amx_Allot(AMX *amx, int cells, cell *address, cell **physaddr);
int amx_Release(AMX *amx, cell address);
int amx_Push(AMX *amx, cell value);
int amx_GetAddr(AMX *amx, cell amx_addr, cell **physaddr);
int amx_SetString(cell *dest, const char *source, int pack, int use_wchar, size_t size);

} /* extern "C" */

/* ------------------------------------------------------------------ */
/* Макросы экспорта плагина                                           */
/* ------------------------------------------------------------------ */

#if defined(_WIN32)
  #define PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
  #define PLUGIN_EXPORT extern "C" __attribute__((visibility("default")))
#endif
#define PLUGIN_CALL

/* ------------------------------------------------------------------ */
/* Настройки                                                          */
/* ------------------------------------------------------------------ */

#define NAME_LEN     48   /* длина имени паблика (с нулём)      */
#define STR_LEN      32   /* длина строкового аргумента (с нулём) */
#define STR_BUDGET   192  /* суммарный бюджет строк на таймер  */
#define MAX_ARGS     8    /* максимум аргументов               */

/* ------------------------------------------------------------------ */
/* Структура таймера                                                  */
/* ------------------------------------------------------------------ */

struct FixedTimer {
  int               id;
  AMX*              amx;
  char              name[NAME_LEN];
  unsigned int      interval;      /* мс          */
  unsigned long long next;         /* абсолютная точка на монотонной сетке */
  bool              repeating;
  bool              dead;
  int               argc;
  unsigned char     fmt[MAX_ARGS];
  int               ival[MAX_ARGS];
  char              sval[MAX_ARGS][STR_LEN];
};

static FixedTimer*       g_timers   = nullptr;
static int               g_count    = 0;
static int               g_capacity = 0;
static int               g_nextId   = 1;
static bool              g_dirty    = false;

/* ------------------------------------------------------------------ */
/* Монотонное время                                                   */
/* ------------------------------------------------------------------ */

static unsigned long long MonoMs()
{
#if defined(_WIN32)
  static LARGE_INTEGER freq;
  static bool haveFreq = false;
  if (!haveFreq) {
    QueryPerformanceFrequency(&freq);
    haveFreq = true;
  }
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return (unsigned long long)(c.QuadPart * 1000ULL) / (unsigned long long)freq.QuadPart;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL;
#endif
}

/* ------------------------------------------------------------------ */
/* Динамический массив (без STL)                                      */
/* ------------------------------------------------------------------ */

static bool EnsureCapacity()
{
  if (g_count < g_capacity) return true;
  int newCap = (g_capacity == 0) ? 64 : g_capacity * 2;
  FixedTimer* p = (FixedTimer*)realloc(g_timers, (size_t)newCap * sizeof(FixedTimer));
  if (!p) return false;
  g_timers = p;
  g_capacity = newCap;
  return true;
}

static FixedTimer* FindById(int id)
{
  for (int i = 0; i < g_count; ++i)
    if (!g_timers[i].dead && g_timers[i].id == id) return &g_timers[i];
  return nullptr;
}

/* ------------------------------------------------------------------ */
/* Создание таймера из Pawn-стека                                     */
/* ------------------------------------------------------------------ */

static cell MakeTimer(AMX* amx, const cell* params, bool withArgs)
{
  /* --- имя паблика --- */
  cell* src = nullptr;
  if (amx_GetAddr(amx, params[1], &src) != AMX_ERR_NONE || !src) return 0;

  char name[NAME_LEN];
  int n = 0;
  while (n < NAME_LEN - 1 && src[n] != 0) { name[n] = (char)src[n]; ++n; }
  name[n] = 0;
  if (name[0] == 0) return 0;

  /* --- интервал и повтор --- */
  int interval = (int)params[2];
  if (interval < 0) interval = 0;
  int repeating = (params[3] != 0) ? 1 : 0;
  if (interval == 0) repeating = 0; /* повтор с нулевым интервалом = вечный цикл в одном тике */

  /* --- формат и аргументы (сначала во временные буферы) --- */
  int argc = 0;
  unsigned char fmt[MAX_ARGS];
  int  ival[MAX_ARGS];
  char sval[MAX_ARGS][STR_LEN];

  if (withArgs) {
    cell* fmtAddr = nullptr;
    if (amx_GetAddr(amx, params[4], &fmtAddr) != AMX_ERR_NONE || !fmtAddr) return 0;

    int budget = STR_BUDGET;
    int fi = 0; /* индекс в формате  */
    int pi = 5; /* индекс параметра  */

    while (fi < MAX_ARGS && fmtAddr[fi] != 0) {
      char c = (char)fmtAddr[fi];
      ++fi;
      if (c == 's') {
        if (budget <= 0) return 0;
        cell* sa = nullptr;
        if (amx_GetAddr(amx, params[pi], &sa) != AMX_ERR_NONE || !sa) return 0;
        int maxLen = STR_LEN - 1;
        if (budget < maxLen) maxLen = budget;
        int len = 0;
        while (len < maxLen && sa[len] != 0) { sval[argc][len] = (char)sa[len]; ++len; }
        sval[argc][len] = 0;
        budget -= len;
        fmt[argc] = (unsigned char)'s';
        ival[argc] = 0;
        ++argc; ++pi;
      } else if (c == 'i' || c == 'd' || c == 'f' || c == 'w' || c == 'c') {
        fmt[argc] = (unsigned char)c;
        ival[argc] = (int)params[pi];
        ++argc; ++pi;
      } else {
        return 0; /* 'v', 'a' и прочее не поддерживаются */
      }
    }
  }

  /* --- создание слота --- */
  if (!EnsureCapacity()) return 0;

  FixedTimer* t = &g_timers[g_count];
  ++g_count;

  t->id = g_nextId++;
  t->amx = amx;
  t->interval = (unsigned int)interval;
  t->next = MonoMs() + (unsigned long long)interval;
  t->repeating = (repeating != 0);
  t->dead = false;
  t->argc = argc;
  strcpy(t->name, name);
  for (int i = 0; i < argc; ++i) {
    t->fmt[i] = fmt[i];
    t->ival[i] = ival[i];
  }
  memcpy(t->sval, sval, (size_t)argc * STR_LEN);

  return (cell)t->id;
}

/* ------------------------------------------------------------------ */
/* Исполнение одного таймера                                          */
/* ------------------------------------------------------------------ */

static void RunTimerOne(FixedTimer* t, unsigned long long now)
{
  int pubIdx = 0;
  if (amx_FindPublic(t->amx, t->name, &pubIdx) != AMX_ERR_NONE) {
    t->dead = true; /* паблик исчез — таймер больше не нужен */
    return;
  }

  cell addrs[MAX_ARGS];
  cell firstAllot = 0;
  bool hasAllot = false;

  /* 1) аллоцируем строки */
  for (int i = 0; i < t->argc; ++i) {
    if (t->fmt[i] != 's') continue;
    int len = (int)strlen(t->sval[i]);
    cell addr = 0;
    cell* phys = nullptr;
    if (amx_Allot(t->amx, len + 1, &addr, &phys) != AMX_ERR_NONE || !phys) {
      if (hasAllot) amx_Release(t->amx, firstAllot);
      t->dead = true;
      return;
    }
    if (!hasAllot) { firstAllot = addr; hasAllot = true; }
    amx_SetString(phys, t->sval[i], 0, 0, (size_t)len + 1);
    addrs[i] = addr;
  }

  /* 2) пушим аргументы в обратном порядке (стек Pawn — LIFO) */
  for (int i = t->argc - 1; i >= 0; --i) {
    cell v = (t->fmt[i] == 's') ? addrs[i] : (cell)t->ival[i];
    amx_Push(t->amx, v);
  }

  /* 3) исполняем */
  cell ret = 0;
  amx_Exec(t->amx, &ret, pubIdx);

  /* 4) освобождаем строки */
  if (hasAllot) amx_Release(t->amx, firstAllot);

  /* 5) планируем следующий тик */
  if (t->repeating && t->interval > 0) {
    t->next += t->interval;
    if (t->next <= now) t->next = now + t->interval; /* защита от серийного догоняния */
  } else {
    t->dead = true;
  }
}

/* ------------------------------------------------------------------ */
/* Нативы                                                             */
/* ------------------------------------------------------------------ */

static cell AMX_NATIVE_CALL N_SetTimer(AMX* amx, const cell* params)
{
  return MakeTimer(amx, params, false);
}

static cell AMX_NATIVE_CALL N_SetTimerEx(AMX* amx, const cell* params)
{
  return MakeTimer(amx, params, true);
}

static cell AMX_NATIVE_CALL N_KillTimer(AMX* amx, const cell* params)
{
  (void)amx;
  FixedTimer* t = FindById((int)params[1]);
  if (t) {
    t->dead = true;
    g_dirty = true;
    return 1;
  }
  return 0;
}

static cell AMX_NATIVE_CALL N_GetTickCount(AMX* amx, const cell* params)
{
  (void)amx; (void)params;
  return (cell)MonoMs();
}

static const AMX_NATIVE_INFO g_natives[] = {
  { "SetTimer",     N_SetTimer     },
  { "SetTimerEx",   N_SetTimerEx   },
  { "KillTimer",    N_KillTimer    },
  { "GetTickCount", N_GetTickCount },
  { nullptr,        nullptr        }
};

/* ------------------------------------------------------------------ */
/* Экспорты плагина                                                   */
/* ------------------------------------------------------------------ */

PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
  return 0x20000 | 0x10 | 0x20; /* SUPPORTS_VERSION | AMX_NATIVES | PROCESS_TICK */
}

PLUGIN_EXPORT bool PLUGIN_CALL Load(void** ppData)
{
  (void)ppData;
  return true;
}

PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
  free(g_timers);
  g_timers = nullptr;
  g_count = 0;
  g_capacity = 0;
  g_dirty = false;
}

PLUGIN_EXPORT int PLUGIN_CALL AmxLoad(AMX* amx)
{
  return amx_Register(amx, g_natives, -1);
}

PLUGIN_EXPORT int PLUGIN_CALL AmxUnload(AMX* amx)
{
  int w = 0;
  for (int r = 0; r < g_count; ++r) {
    if (g_timers[r].amx == amx) { g_dirty = true; continue; }
    g_timers[w++] = g_timers[r];
  }
  g_count = w;
  if (g_count == 0 && g_timers) {
    free(g_timers);
    g_timers = nullptr;
    g_capacity = 0;
  }
  return 0;
}

PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
  unsigned long long now = MonoMs();
  int n = g_count;

  for (int i = 0; i < n; ++i) {
    FixedTimer local = g_timers[i]; /* копия слота: коллбек может менять массив */
    if (local.dead || local.next > now) continue;

    RunTimerOne(&local, now);

    /* переносим результат обратно — слот ищем заново по id,
       потому что массив мог переехать (realloc) или укоротиться */
    FixedTimer* dst = nullptr;
    for (int j = 0; j < g_count; ++j)
      if (!g_timers[j].dead && g_timers[j].id == local.id) { dst = &g_timers[j]; break; }

    if (dst) {
      dst->next = local.next;
      dst->dead = local.dead;
    }
    if (local.dead) g_dirty = true;
  }

  if (g_dirty) {
    int w = 0;
    for (int r = 0; r < g_count; ++r)
      if (!g_timers[r].dead) g_timers[w++] = g_timers[r];
    g_count = w;
    g_dirty = false;
  }
}
