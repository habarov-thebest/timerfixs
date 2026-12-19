/*
 * Минимальный amx.h для SA-MP-плагинов.
 * Подписи функций и типы соответствуют Pawn 3.2 из официального SA-MP SDK
 * (maddinat0r/samp-plugin-sdk). Структура AMX оставлена непрозрачной:
 * плагин работает с ней только через таблицу функций сервера
 * (см. amxplugin.cpp), поэтому внутренняя разметка полей не требуется.
 */

#ifndef AMX_H_INCLUDED
#define AMX_H_INCLUDED

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if !defined PAWN_CELL_SIZE
	#define PAWN_CELL_SIZE 32 /* SA-MP использует 32-битные ячейки */
#endif

typedef uint32_t ucell;
typedef int32_t  cell;

#ifndef AMXAPI
	#define AMXAPI
#endif

/* В SA-MP нативные функции плагинов вызываются сервером с обычным
 * (cdecl) соглашением вызова — оставляем определение пустым. */
#ifndef AMX_NATIVE_CALL
	#define AMX_NATIVE_CALL
#endif

struct tagAMX;
typedef struct tagAMX AMX;

typedef cell (AMX_NATIVE_CALL *AMX_NATIVE)(struct tagAMX *amx, cell *params);

typedef struct tagAMX_NATIVE_INFO {
	const char *name;
	AMX_NATIVE  func;
} AMX_NATIVE_INFO;

/* Коды ошибок Pawn AMX */
enum {
	AMX_ERR_NONE = 0,
	AMX_ERR_ERROR,
	AMX_ERR_EXIT,
	AMX_ERR_ASSERT,
	AMX_ERR_STACKERR,
	AMX_ERR_BOUNDS,
	AMX_ERR_MEMACCESS,
	AMX_ERR_INVINSTR,
	AMX_ERR_STACKLOW,
	AMX_ERR_HEAPLOW,
	AMX_ERR_CALLBACK,
	AMX_ERR_NATIVE,
	AMX_ERR_DIVIDE,
	AMX_ERR_SLEEP,
	AMX_ERR_PLUGINS,
	AMX_ERR_VERSION,
	AMX_ERR_INDEX,
	AMX_ERR_USERD,
	AMX_ERR_INIT,
	AMX_ERR_DATA,
	AMX_ERR_INIT_JIT,
	AMX_ERR_PARAMS,
	AMX_ERR_DOMAIN,
	AMX_ERR_GENERAL,
};

/* Функции, реализованные в amxplugin.cpp через таблицу сервера */
int AMXAPI amx_Exec(AMX *amx, cell *retval, int index);
int AMXAPI amx_FindPublic(AMX *amx, const char *funcname, int *index);
int AMXAPI amx_GetAddr(AMX *amx, cell amx_addr, cell **phys_addr);
int AMXAPI amx_GetString(char *dest, const cell *source, int use_wchar, size_t size);
int AMXAPI amx_Push(AMX *amx, cell value);
int AMXAPI amx_PushString(AMX *amx, cell *amx_addr, cell **phys_addr, const char *string, int pack, int use_wchar);
int AMXAPI amx_RaiseError(AMX *amx, int error);
int AMXAPI amx_Register(AMX *amx, const AMX_NATIVE_INFO *nativelist, int number);
int AMXAPI amx_Release(AMX *amx, cell amx_addr);
int AMXAPI amx_StrLen(const cell *cstring, int *length);

#ifdef __cplusplus
}
#endif

#endif /* AMX_H_INCLUDED */
