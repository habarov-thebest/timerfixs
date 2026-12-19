#if defined _timerfix_included
	#endinput
#endif
#define _timerfix_included

native SetTimerFix(const funcname[], interval, bool:repeating);
native SetTimerFixEx(const funcname[], interval, bool:repeating, const format[], {Float,_}:...);
native KillTimerFix(timerid);

// Прозрачно подменяем стандартные таймеры на точные.
// Все вызовы ниже этого инклуда (в т.ч. из инклудов, подключённых дальше)
// автоматически уйдут в плагин.
#define SetTimer    SetTimerFix
#define SetTimerEx  SetTimerFixEx
#define KillTimer   KillTimerFix
