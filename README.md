# TimerFix — точные таймеры для SA-MP

Плагин заменяет стандартные `SetTimer` / `SetTimerEx` / `KillTimer` на версии
без дрейфа: срабатывание вычисляется по системным часам
(`std::chrono::steady_clock`), а не по тикам сервера. Длинные интервалы
(минуты и больше) больше не убегают на несколько секунд.

## Структура проекта

```
timerfix-plugin/
├── timerfix.cpp            исходник плагина
├── amxplugin.cpp           обёртки AMX-функций (через таблицу pAMXFunctions)
├── plugincommon.h          официальный заголовок SDK (maddinat0r/samp-plugin-sdk);
│                           изменён только экспорт на Windows: вместо .def-файла
│                           используется __declspec(dllexport)
├── amx/amx.h               минимальный amx.h (подписи соответствуют официальному SDK;
│                           можно заменить полной версией из репозитория SDK)
├── timerfix.inc            include для Pawn: подменяет стандартные таймеры
└── .github/workflows/build.yml  автосборка timerfix.so (x86) и timerfix.dll (x86)
```

## Сборка через GitHub Actions

1. Создайте репозиторий и загрузите в него все файлы из этой папки.
2. При первом пуше Actions соберёт оба файла — скачайте их из раздела
   **Artifacts** готового запуска.

Локально (Linux): `g++ -m32 -shared -fPIC -O2 -DLINUX timerfix.cpp amxplugin.cpp -o timerfix.so`
(нужен пакет `g++-multilib`). Для Windows удобнее тот же Actions-запуск.

## Установка

1. `timerfix.so` / `timerfix.dll` — в папку `plugins/`.
2. В `server.cfg`: `plugins timerfix` (Linux: `plugins timerfix.so`).
3. `timerfix.inc` — в `pawno/include/`, в моде: `#include <timerfix>`
   **после** `#include <a_samp>`.

## Использование

```pawn
#include <a_samp>
#include <timerfix>

public OnGameModeInit()
{
    // 510 секунд (600 сек минус 15%) — теперь без дрейфа
    SetTimer("OneMinuteTimer", 1000 * 600 * 85 / 100, false);
    return 1;
}
```

`SetTimerFixEx` принимает аргументы так же, как стандартный `SetTimerEx`:
`SetTimerFixEx("TimerFunc", 1000, true, "dsf", playerid, 42, 1.5);`

## Отличия от стандартных таймеров

- Точность срабатывания — до ближайшего тика сервера, но без накопления:
  задержавшийся тик не сдвигает последующие запуски, они остаются привязаны
  к абсолютному времени.
- Таймеры привязаны к скрипту, который их создал (как у встроенных):
  паблик вызывается только в том моде/фильтрскрипте, где был создан таймер.
- При выгрузке скрипта его таймеры удаляются автоматически.
