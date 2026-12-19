/*
 * Обёртки AMX-функций для SA-MP-плагинов.
 * Все вызовы маршрутизируются через таблицу PLUGIN_AMX_EXPORT,
 * которую сервер передаёт плагину в Load()
 * (ppData[PLUGIN_DATA_AMX_EXPORTS] -> pAMXFunctions).
 * Шаблон — официальный amxplugin.cpp из SA-MP Plugin SDK.
 */

#include "amx/amx.h"
#include "plugincommon.h"

void *pAMXFunctions = NULL;

int AMXAPI amx_Exec(AMX *amx, cell *retval, int index)
{
	typedef int (AMXAPI *AMX_EXEC)(AMX *amx, cell *retval, int index);
	return reinterpret_cast<AMX_EXEC>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_Exec])(amx, retval, index);
}

int AMXAPI amx_FindPublic(AMX *amx, const char *funcname, int *index)
{
	typedef int (AMXAPI *AMX_FINDPUBLIC)(AMX *amx, const char *funcname, int *index);
	return reinterpret_cast<AMX_FINDPUBLIC>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_FindPublic])(amx, funcname, index);
}

int AMXAPI amx_GetAddr(AMX *amx, cell amx_addr, cell **phys_addr)
{
	typedef int (AMXAPI *AMX_GETADDR)(AMX *amx, cell amx_addr, cell **phys_addr);
	return reinterpret_cast<AMX_GETADDR>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_GetAddr])(amx, amx_addr, phys_addr);
}

int AMXAPI amx_GetString(char *dest, const cell *source, int use_wchar, size_t size)
{
	typedef int (AMXAPI *AMX_GETSTRING)(char *dest, const cell *source, int use_wchar, size_t size);
	return reinterpret_cast<AMX_GETSTRING>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_GetString])(dest, source, use_wchar, size);
}

int AMXAPI amx_Push(AMX *amx, cell value)
{
	typedef int (AMXAPI *AMX_PUSH)(AMX *amx, cell value);
	return reinterpret_cast<AMX_PUSH>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_Push])(amx, value);
}

int AMXAPI amx_PushString(AMX *amx, cell *amx_addr, cell **phys_addr, const char *string, int pack, int use_wchar)
{
	typedef int (AMXAPI *AMX_PUSHSTRING)(AMX *amx, cell *amx_addr, cell **phys_addr, const char *string, int pack, int use_wchar);
	return reinterpret_cast<AMX_PUSHSTRING>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_PushString])(amx, amx_addr, phys_addr, string, pack, use_wchar);
}

int AMXAPI amx_RaiseError(AMX *amx, int error)
{
	typedef int (AMXAPI *AMX_RAISEERROR)(AMX *amx, int error);
	return reinterpret_cast<AMX_RAISEERROR>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_RaiseError])(amx, error);
}

int AMXAPI amx_Register(AMX *amx, const AMX_NATIVE_INFO *nativelist, int number)
{
	typedef int (AMXAPI *AMX_REGISTER)(AMX *amx, const AMX_NATIVE_INFO *nativelist, int number);
	return reinterpret_cast<AMX_REGISTER>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_Register])(amx, nativelist, number);
}

int AMXAPI amx_Release(AMX *amx, cell amx_addr)
{
	typedef int (AMXAPI *AMX_RELEASE)(AMX *amx, cell amx_addr);
	return reinterpret_cast<AMX_RELEASE>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_Release])(amx, amx_addr);
}

int AMXAPI amx_StrLen(const cell *cstring, int *length)
{
	typedef int (AMXAPI *AMX_STRLEN)(const cell *cstring, int *length);
	return reinterpret_cast<AMX_STRLEN>(reinterpret_cast<void **>(pAMXFunctions)[PLUGIN_AMX_EXPORT_StrLen])(cstring, length);
}
