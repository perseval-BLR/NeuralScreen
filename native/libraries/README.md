# Libraries (BYO - bring your own)

Shipped here: `nvngx_dlssnr.dll` 310.9.16, NVIDIA's official NR runtime with
two models, Full and Lite. The worker tries it first; 310.8 in `native/` is
the fallback.

- **RTX 50:** nothing to do - 310.9.16 runs. NR version (quick panel, Fine
  tuning) picks the model. Full, the default, is the steadier and stronger
  one. Lite takes about half the time - RTX 5080, 2560x1440: 2.2 ms against
  3.9 ms, at the top processing resolution 3.1 ms against 6.8 ms - but its
  effect is about a third weaker and a still picture flickers 2-3 times as
  much.
- **RTX 40 and older (40, 30, 20):** 310.9.16 does not create the feature on
  these cards (seen on RTX 30 and 40). Nothing to do either: the first start
  checks it, sees it fail and runs 310.8 - that start takes a few seconds
  longer, the failure is remembered, later starts go straight to 310.8. That
  first start says "The NR runtime in native\libraries\ does not run on this
  card - using the bundled one" (once; again after an update, a new driver or
  another card), and the NR version line says "Full (310.8.0)": 310.8 has one model, the full
  one.
  Delete this `nvngx_dlssnr.dll` to skip the first check; an update archive brings it back, so delete it again after updating.
- **Something broke after the update** (no start, no picture): delete this
  `nvngx_dlssnr.dll`, start again and send a diagnostic bundle with the issue.

Place your own NVIDIA runtime DLLs here; they win over the bundled copies
in the parent (`native/`) directory. Files are loaded by exact name:

- `nvngx_dlssg.dll` - DLSS Frame Generation (Settings -> Processing ->
  DLSS Frame Generation). Without it the FG switch reports
  "nvngx_dlssg.dll load failed" and stays off.
- `nvngx_dlssnr.dll` - the Neural Rendering runtime. Override also
  possible via the `nr_dll` config key (path) or the `NS_NR_DLL`
  environment variable - those take priority over this folder.

Where to get DLLs: DLSS Swapper, or the official NVIDIA/DLSS GitHub
repository (`lib/Windows_x86_64/rel/`). Match the DLL's architecture
requirements - the app reports supported kernels at startup.

Removed with the library auto-updater (2026-09-14): the app no longer
downloads anything on its own; it stays fully offline.

---

# Библиотеки (устанавливаются вручную)

В комплекте здесь: `nvngx_dlssnr.dll` 310.9.16, официальный рантайм NR от
NVIDIA с двумя моделями, Full и Lite. Воркер пробует его первым; 310.8 в
`native/` - запасной.

- **RTX 50:** ничего делать не нужно - работает 310.9.16. Модель выбирает
  «Версия NR» (быстрая панель, «Тонкая настройка»). Full, по умолчанию, -
  ровнее и сильнее. Lite тратит примерно вдвое меньше времени - RTX 5080,
  2560x1440: 2.2 мс против 3.9 мс, на максимальном разрешении обработки
  3.1 мс против 6.8 мс, - но эффект примерно на треть слабее, а неподвижная
  картинка мерцает в 2-3 раза сильнее.
- **RTX 40 и старше (40, 30, 20):** на этих картах 310.9.16 не создаёт фичу
  (проверено на RTX 30 и 40). Делать тоже ничего не нужно: первый запуск
  проверит его, увидит отказ и запустит 310.8 - этот запуск дольше на
  несколько секунд, отказ запоминается, дальше программа сразу берёт 310.8.
  Этот первый запуск сообщит «Рантайм NR из native\libraries\ не работает
  на этой видеокарте - используется встроенный» (один раз; снова - после
  обновления, смены драйвера или карты), а строка «Версия NR» покажет
  «Full (310.8.0)»: в 310.8 одна модель, полная. Удалите этот `nvngx_dlssnr.dll`, чтобы
  обойтись без первой проверки; архив
  обновления вернёт его, поэтому после обновления удалите снова.
- **После обновления что-то сломалось** (не запускается, нет картинки):
  удалите этот `nvngx_dlssnr.dll`, запустите снова и приложите к тикету
  диагностический пакет.

Положите свои DLL рантаймы NVIDIA сюда; файлы из этой папки имеют
приоритет над копиями в родительской (`native/`). Загрузка идёт по
точному имени файла:

- `nvngx_dlssg.dll` - DLSS Frame Generation (Настройки -> Обработка ->
  DLSS Frame Generation). Без него переключатель сообщит
  "nvngx_dlssg.dll load failed" и останется выключенным.
- `nvngx_dlssnr.dll` - рантайм нейрорендеринга. Альтернативный
  переопределитель - ключ `nr_dll` в config.json (путь) или переменная
  окружения `NS_NR_DLL` - они имеют приоритет над этой папкой.

Где взять: DLSS Swapper или официальный репозиторий NVIDIA/DLSS на
GitHub (`lib/Windows_x86_64/rel/`). Следите за архитектурными
требованиями DLL - приложение проверяет поддержку при старте.

Выпущено вместе с удалением автообновления библиотек (14.09.2026):
программа больше ничего не скачивает сама и остаётся полностью офлайн.
