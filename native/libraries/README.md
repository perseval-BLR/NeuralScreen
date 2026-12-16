# Libraries (BYO - bring your own)

Shipped here: `nvngx_dlssnr.dll` 310.9.16 (NVIDIA's official NR runtime with
the lighter model B). It runs on RTX 50; on RTX 40 and older it does not
create the feature, and the program falls back to the bundled 310.8 in
`native/` by itself. Delete it on those cards to skip that check and its
message at start. See README, "NR runtimes".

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

В комплекте здесь: `nvngx_dlssnr.dll` 310.9.16 (официальный рантайм NR от
NVIDIA с лёгкой моделью B). Работает на RTX 50; на RTX 40 и старше не
создаёт фичу, и программа сама переходит на встроенный 310.8 из `native/`.
На таких картах его можно удалить - не будет проверки и сообщения при
запуске. Подробнее - README, «Рантаймы NR».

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
