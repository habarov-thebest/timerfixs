/* ============================================================================
 *  timers - минималистичный плагин таймеров для SA-MP / open.mp (legacy)
 *
 *  - перехват SetTimer, SetTimerEx, KillTimer и GetTickCount
 *  - динамический массив без STL: realloc с удвоением, стабильные id
 *  - коллбеки исполняются строго в основном потоке, из ProcessTick
 *  - amx_Allot/amx_GetAddr берутся напрямую из таблицы AMX-функций сервера
 *    (индексы 3 и 13 по plugin.h SA-MP SDK), строки пишутся в физическую
 *    память AMX (unpacked), освобождение - через amx_Release
 *
 *  Файл самодостаточный: не требует plugincommon.h и amx.h.
 *  От amxplugin.cpp нужны только: amx_Register, amx_FindPublic,
 *  amx_Exec, amx_Push, amx_Release.
 * ============================================================================ */

#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall QueryPerformanceCounter(unsigned long long *);
extern "C" __declspec(dllimport) int __stdcall QueryPerformanceFrequency(unsigned long long *);
#endif

/* ------------------------------------------------------------------ */
/*  Базовые типы AMX - без SDK-инклудов                                */
/* ------------------------------------------------------------------ */

typedef struct tagAMX AMX;
typedef int32_t cell;

typedef cell (*AmxNative)(AMX *, cell *);

typedef struct {
  const char *name;
  AmxNative   func;
} AmxNativeInfo;

/* индексы в таблице AMX-функций сервера (PLUGIN_AMX_EXPORT из plugin.h) */
#define AMX_TABLE_ALLOT     3
#define AMX_TABLE_GETADDR  13

/* ppData в Load: PLUGIN_DATA_LOGPRINTF = 0, PLUGIN_DATA_AMX_EXPORTS = 0x10 */
#define PPDATA_AMX_EXPORTS 0x10

#define AMX_ERR_NONE 0

/* ------------------------------------------------------------------ */
/*  Экспорт-макросы                                                    */
/* ------------------------------------------------------------------ */

#ifdef _WIN32
  #define PLUGIN_EXPORT    extern "C" __declspec(dllexport)
  #define AMX_NATIVE_CALL  __cdecl
#else
  #define PLUGIN_EXPORT    extern "C"
  #define AMX_NATIVE_CALL
#endif
#define PLUGIN_CALL

/* ------------------------------------------------------------------ */
/*  Функции AMX, которые предоставляет amxplugin.cpp из SDK            */
/* ------------------------------------------------------------------ */

extern "C" {
int amx_Register  (AMX *amx, const AmxNativeInfo *nativelist, int number);
int amx_FindPublic(AMX *amx, const char *name, int *index);
int amx_Exec      (AMX *amx, cell *retval, int index);
int amx_Push      (AMX *amx, cell value);
int amx_Release   (AMX *amx, cell address);
}

/* ------------------------------------------------------------------ */
/*  Конфиг и структура таймера                                         */
/* ------------------------------------------------------------------ */

#define NAME_LEN     64   /* максимум символов в имени паблика             */
#define ARG_STR_LEN  32   /* максимум символов в строковом аргументе       */
#define STR_BUDGET   192  /* суммарный лимит байт на строки одного вызова  */
#define MAX_ARGS     8

struct FixedTimer {
  AMX               *amx;
  int                publicIndex;
  int                id;
  bool               repeating;
  bool               dead;
  unsigned long long interval;   /* интервал, мс */
  unsigned long long next;       /* абсолютный дедлайн */
  int                argc;
  char               name[NAME_LEN];
  char               fmt[MAX_ARGS + 1];
  cell               vals[MAX_ARGS];
  char               strs[MAX_ARGS][ARG_STR_LEN];
};

static FixedTimer *g_timers    = NULL;
static int         g_count     = 0;
static int         g_capacity  = 0;
static int         g_nextId    = 1;
static int         g_dirty     = 0;
static void      **g_amxTable  = NULL;

/* ------------------------------------------------------------------ */
/*  Монотонное время                                                   */
/* ------------------------------------------------------------------ */

static unsigned long long MonoMs()
{
#ifdef _WIN32
  static unsigned long long freq = 0;
  unsigned long long c = 0;
  if (freq == 0) {
    QueryPerformanceFrequency(&freq);
    if (freq == 0) freq = 1000;
  }
  QueryPerformanceCounter(&c);
  return c * 1000ULL / freq;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL;
#endif
}

/* ------------------------------------------------------------------ */
/*  Доступ к AMX-функциям сервера через таблицу                        */
/* ------------------------------------------------------------------ */

static int AmxAllot(AMX *amx, int cells, cell *amxAddr, cell **physAddr)
{
  if (g_amxTable == NULL || g_amxTable[AMX_TABLE_ALLOT] == NULL)
    return 1;
  typedef int (*AmxFnAllot)(AMX *, int, cell *, cell **);
  return ((AmxFnAllot)g_amxTable[AMX_TABLE_ALLOT])(amx, cells, amxAddr, physAddr);
}

static int AmxGetAddr(AMX *amx, cell amxAddr, cell **physAddr)
{
  if (g_amxTable == NULL || g_amxTable[AMX_TABLE_GETADDR] == NULL)
    return 1;
  typedef int (*AmxFnGetAddr)(AMX *, cell, cell **);
  return ((AmxFnGetAddr)g_amxTable[AMX_TABLE_GETADDR])(amx, amxAddr, physAddr);
}

/* ------------------------------------------------------------------ */
/*  Чтение unpacked-строки из памяти AMX                               */
/* ------------------------------------------------------------------ */

static int ReadPawnString(AMX *amx, cell amxAddr, char *out, int maxLen)
{
  cell *phys = NULL;
  if (amxAddr == 0 || out == NULL || maxLen < 1) return -1;
  if (AmxGetAddr(amx, amxAddr, &phys) != AMX_ERR_NONE || phys == NULL) return -1;
  int n = 0;
  while (n < maxLen - 1) {
    cell c = phys[n];
    if (c == 0) break;
    out[n] = (char)(c & 0xFF);
    n++;
  }
  out[n] = '\0';
  return n;
}

/* ------------------------------------------------------------------ */
/*  Динамический массив (без STL)                                      */
/* ------------------------------------------------------------------ */

static bool EnsureCapacity()
{
  if (g_count < g_capacity) return true;
  int newCap = (g_capacity == 0) ? 64 : g_capacity * 2;
  FixedTimer *p = (FixedTimer *)realloc(g_timers, (size_t)newCap * sizeof(FixedTimer));
  if (p == NULL) return false;
  g_timers = p;
  g_capacity = newCap;
  return true;
}

static int FindById(int id)
{
  for (int i = 0; i < g_count; i++)
    if (!g_timers[i].dead && g_timers[i].id == id) return i;
  return -1;
}

static void MarkDeadById(int id)
{
  int j = FindById(id);
  if (j >= 0) {
    g_timers[j].dead = true;
    g_dirty = 1;
  }
}

static void Compact()
{
  int w = 0;
  for (int i = 0; i < g_count; i++) {
    if (!g_timers[i].dead) {
      if (w != i) g_timers[w] = g_timers[i];
      w++;
    }
  }
  g_count = w;
  g_dirty = 0;
}

/* ------------------------------------------------------------------ */
/*  Создание таймера                                                   */
/* ------------------------------------------------------------------ */

static cell MakeTimer(AMX *amx, cell *params, bool hasFormat)
{
  FixedTimer t;
  memset(&t, 0, sizeof(t));

  int nargs = (int)(params[0] / (int)sizeof(cell));

  t.amx = amx;
  t.id  = g_nextId++;
  t.interval  = (params[2] > 0) ? (unsigned long long)params[2] : 0;
  t.repeating = (params[3] != 0);
  if (t.interval == 0) t.repeating = false;   /* повтор с нулевым интервалом запрещён */
  t.next = MonoMs() + t.interval;

  /* SetTimer:      (name, interval, repeating)            -> 3 аргумента */
  /* SetTimerEx:    (name, interval, repeating, fmt, ...)  -> 4 + кол-во  */
  if (ReadPawnString(amx, params[1], t.name, NAME_LEN) < 0) return 0;

  int idx = -1;
  if (amx_FindPublic(amx, t.name, &idx) != AMX_ERR_NONE || idx < 0) return 0;
  t.publicIndex = idx;

  if (hasFormat) {
    char fmt[MAX_ARGS + 2];
    int flen = ReadPawnString(amx, params[4], fmt, MAX_ARGS + 1);
    if (flen < 0 || flen > MAX_ARGS) return 0;
    if (nargs < 4 + flen) return 0;   /* аргументов в стеке меньше, чем в формате */
    int budget = 0;
    for (int i = 0; i < flen; i++) {
      char c = fmt[i];
      if (c == 's') {
        if (ReadPawnString(amx, params[5 + i], t.strs[t.argc], ARG_STR_LEN) < 0) return 0;
        budget += (int)strlen(t.strs[t.argc]) + 1;
        t.fmt[t.argc++] = 's';
      } else if (c == 'i' || c == 'd' || c == 'b' || c == 'f') {
        t.vals[t.argc] = params[5 + i];
        t.fmt[t.argc++] = c;
      } else {
        return 0;   /* массивы ('a', 'v' и т.п.) не поддерживаются */
      }
    }
    if (budget > STR_BUDGET) return 0;
  }

  if (!EnsureCapacity()) return 0;
  g_timers[g_count++] = t;
  return (cell)t.id;
}

/* ------------------------------------------------------------------ */
/*  Исполнение таймера                                                 */
/* ------------------------------------------------------------------ */

static void RunTimer(int slot)
{
  FixedTimer copy = g_timers[slot];   /* копия: массив может переехать из-за realloc */
  AMX *amx = copy.amx;

  int   strOff[MAX_ARGS];
  int   total = 0;
  cell  firstAddr = 0;
  cell *phys = NULL;

  for (int i = 0; i < copy.argc; i++)
    if (copy.fmt[i] == 's') {
      strOff[i] = total;
      total += (int)strlen(copy.strs[i]) + 1;
    }

  if (total > 0) {
    if (AmxAllot(amx, total, &firstAddr, &phys) != AMX_ERR_NONE || phys == NULL) {
      MarkDeadById(copy.id);
      return;
    }
    for (int i = 0; i < copy.argc; i++) {
      if (copy.fmt[i] != 's') continue;
      const char *s = copy.strs[i];
      cell *dst = phys + strOff[i];
      int n = (int)strlen(s);
      for (int k = 0; k <= n; k++)
        dst[k] = (cell)(unsigned char)s[k];   /* unpacked: по байту на ячейку */
    }
  }

  /* amx_Push кладёт аргументы на стек: пушим в обратном порядке */
  for (int i = copy.argc - 1; i >= 0; i--) {
    cell v = (copy.fmt[i] == 's') ? (cell)(firstAddr + strOff[i]) : copy.vals[i];
    amx_Push(amx, v);
  }

  cell ret = 0;
  int err = amx_Exec(amx, &ret, copy.publicIndex);

  if (total > 0)
    amx_Release(amx, firstAddr);

  int j = FindById(copy.id);
  if (j < 0) return;   /* коллбек убил сам этот таймер */

  if (err != AMX_ERR_NONE || !copy.repeating) {
    g_timers[j].dead = true;
    g_dirty = 1;
  } else {
    unsigned long long now = MonoMs();
    unsigned long long nx = g_timers[j].next + copy.interval;
    if (nx <= now) nx = now + copy.interval;   /* защита от догоняния */
    g_timers[j].next = nx;
  }
}

/* ------------------------------------------------------------------ */
/*  Перехват стандартных натив                                         */
/* ------------------------------------------------------------------ */

static cell AMX_NATIVE_CALL Native_SetTimer(AMX *amx, cell *params)
{
  if ((int)(params[0] / (int)sizeof(cell)) < 3) return 0;
  return MakeTimer(amx, params, false);
}

static cell AMX_NATIVE_CALL Native_SetTimerEx(AMX *amx, cell *params)
{
  if ((int)(params[0] / (int)sizeof(cell)) < 4) return 0;
  return MakeTimer(amx, params, true);
}

static cell AMX_NATIVE_CALL Native_KillTimer(AMX *amx, cell *params)
{
  (void)amx;
  if ((int)(params[0] / (int)sizeof(cell)) < 1) return 1;
  MarkDeadById((int)params[1]);
  return 1;
}

static cell AMX_NATIVE_CALL Native_GetTickCount(AMX *amx, cell *params)
{
  (void)amx;
  (void)params;
  return (cell)MonoMs();
}

static AmxNativeInfo g_natives[] = {
  { "SetTimer",     Native_SetTimer     },
  { "SetTimerEx",   Native_SetTimerEx   },
  { "KillTimer",    Native_KillTimer    },
  { "GetTickCount", Native_GetTickCount },
  { NULL, NULL }
};

/* ------------------------------------------------------------------ */
/*  Экспорты плагина                                                   */
/* ------------------------------------------------------------------ */

PLUGIN_EXPORT unsigned int PLUGIN_CALL Supports()
{
  /* SUPPORTS_VERSION | SUPPORTS_AMX_NATIVES | SUPPORTS_PROCESS_TICK */
  return 0x200 | 0x10000 | 0x20000;
}

PLUGIN_EXPORT bool PLUGIN_CALL Load(void **ppData)
{
  if (ppData == NULL) return false;
  g_amxTable = (void **)ppData[PPDATA_AMX_EXPORTS];
  return g_amxTable != NULL;
}

PLUGIN_EXPORT void PLUGIN_CALL Unload()
{
  if (g_timers) free(g_timers);
  g_timers = NULL;
  g_count = 0;
  g_capacity = 0;
  g_amxTable = NULL;
}

PLUGIN_EXPORT int PLUGIN_CALL AmxLoad(AMX *amx)
{
  return amx_Register(amx, g_natives, -1);
}

PLUGIN_EXPORT int PLUGIN_CALL AmxUnload(AMX *amx)
{
  for (int i = 0; i < g_count; i++)
    if (g_timers[i].amx == amx) {
      g_timers[i].dead = true;
      g_dirty = 1;
    }
  Compact();
  if (g_count == 0) {
    free(g_timers);
    g_timers = NULL;
    g_capacity = 0;
  }
  return AMX_ERR_NONE;
}

PLUGIN_EXPORT void PLUGIN_CALL ProcessTick()
{
  if (g_count == 0 || g_timers == NULL) return;
  unsigned long long now = MonoMs();
  int n = g_count;   /* снапшот: таймеры из коллбеков пойдут со следующего тика */
  for (int i = 0; i < n; i++) {
    FixedTimer *t = &g_timers[i];
    if (t->dead || t->amx == NULL) continue;
    if (now < t->next) continue;
    RunTimer(i);
  }
  if (g_dirty) Compact();
}
