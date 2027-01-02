# WACUP CUE Sheet Plug-in (`in_cuesheet.dll`), SQLite NDE Bridge (`nde.dll`), загрузчик x64-плагинов (`gen_bigclock2.dll`), MIDI-синтезатор (`in_midisynth.dll`), TAK-декодер (`in_takdeco.dll`) и WMA-декодер (`in_mfwma.dll`)

[English](README.md) | **Русский**

Нативные **x86 (32-bit)** и **x64 (64-bit)** компоненты для **WACUP (WinAmp Community Update Project)**:
1. **`in_cuesheet.dll`** — полноценный входной плагин для `.cue`-образов со встроенными посэмпловыми декодерами (FLAC, WavPack, MP3, Ogg Vorbis, Opus, WAV, TTA1, TAK, WMA + универсальный fallback через штатные плагины WACUP), бесшовным (gapless) воспроизведением, автоматическим разворачиванием плейлиста, кросс-форматной дедупликацией одиночных треков, автосинхронизацией *Playlist Editor* и интеграцией с Медиатекой.
2. **`nde.dll`** — drop-in замена штатного движка Nullsoft Database Engine (`nde.dll`) на базе **SQLite 3.54.1** с полной бинарной совместимостью по всем 75 ординалам, компилятором NDE-запросов и автоматической разовой миграцией существующих баз `.dat`/`.idx` (`NDETABLE` v1 / `NDETBLv2`).
3. **`gen_bigclock2.dll` (x64)** — загрузчик **сторонних 64-битных плагинов** для x64-сборки WACUP без патчинга `wacup.exe` и `Winamp.dll`: загружает сторонние `in_*.dll`, `gen_*.dll`, `out_*.dll` и `ml_*.dll` и автоматически регистрирует типы файлов входных плагинов в диалоге *Open file(s)* и Медиатеке.
4. **`in_midisynth.dll` (x86 и x64)** — отдельный гибридный MIDI-плагин для `.mid`, `.midi`, `.rmi`, `.rmid`, `.kar` и `.smf` со встроенным программным PCM-синтезатором **TinySoundFont** (любые банки `.sf2` или автоподхват штатного Windows `gm.dls` Roland GS + стерео-реверб), опциональным выводом через системный **Windows MIDI Out (`winmm.dll`)**, поддержкой `ExtendedRead` и нативными диалогами *Configure* / `Alt+3`.
5. **`in_takdeco.dll` (x86 и x64)** — отдельный Unicode-плагин для `.tak` (Tom's lossless Audio Kompressor) на базе официального **TAK 2.3.3 SDK** (`tak_deco_lib.dll`): поддержка 8/16/24-bit и многоканального PCM, посэмпловая перемотка, чтение и атомарное редактирование UTF-8 тегов **APEv2**, ReplayGain, `ExtendedRead` (16/24-bit int и 32-bit float), полная интеграция с Медиатекой на x86 и x64 и нативные диалоги *Configure* / `Alt+3`.
6. **`in_mfwma.dll` (x86 и x64)** — отдельный входной плагин для Windows Media Audio (`.wma`) на базе нативного **Windows Media Foundation** (`mfplat.dll` + `mfreadwrite.dll`), заменяющий DirectShow (`in_what.dll` / `quartz.dll`, падающий с `0xC0000409` CFG на x64 и при остановке на x86): быстрый нативный ASF-парсер тегов, поддержка WMA Standard/Pro/Lossless/Voice, редактирование тегов через Windows Shell `IPropertyStore`, `ExtendedRead` (16/24-bit int и 32-bit float) и нативные диалоги *Configure* / `Alt+3`.
7. **`gen_wacupfix.dll` (x86 и x64)** — отдельный General Purpose плагин с исправлениями багов оригинального WACUP (каждый фикс можно включать/выключать в настройках): зависание дерева разделов Медиатеки (`SkinnedTreeCtrl` и незакрытый `LockRedraw()`), зависшие пути вместо названий треков в *Playlist Editor* (`Winamp.dll`), а также автодобавление проигранных треков в Медиатеку с немедленным обновлением UI и восстановлением потерянных уведомлений (`ml_ll.dll` / `Winamp.dll`).

> Плагин назван `in_cuesheet.dll` (а не `in_cue.dll`), потому что WACUP по умолчанию отключает устаревшие `in_cue.dll` / `gen_cue.dll` в `profile.ini`.

## Быстрая установка (`WACUP_Plugins_Setup.exe`)

Скачайте автономный установщик **`WACUP_Plugins_Setup.exe`** со страницы **[GitHub Releases](https://github.com/mrtag-oss/wacup-cue-plugin/releases/latest)** (один `.exe`-файл без зависимостей; содержит все 15 сжатых DLL для x86 и x64 с проверкой SHA-256, проверкой ABI `Winamp.dll` / `nde.dll`, интерфейсом RU/EN, NTFS-защитой, встроенным автообновлением из GitHub Releases и режимом безопасного обновления WACUP):
- Откройте **`WACUP_Plugins_Setup.exe`**, выберите редакции WACUP (x86 / x64) и нужные компоненты, нажмите **«Установить»** (там же доступны **«Восстановить»**, **«Обновить WACUP...»**, **«Снять Lock»**, **«Удалить»** и **«Обновления»**).
- **Встроенное автообновление установщика**: при запуске тихо проверяет свежий релиз на GitHub Releases в фоне (без ошибок в офлайне) и по кнопке **«Обновления»** — скачивает новый `.exe` по HTTPS (`WinHTTP`), сверяет **SHA-256** с дайджестом релиза на GitHub, атомарно заменяет сам себя и перезапускается.
- Перетащите установщик `WACUP_Preview_*.exe` на `WACUP_Plugins_Setup.exe` (или прямо в открытое окно) для автоматического **безопасного обновления**.
- Поддерживается и консольный режим (`--install`, `--uninstall`, `--restore`, `--lock`, `--unlock`, `--status`, `--safe-update <exe>`, `--check-update`, `--self-update`, `--no-update-check`, `--components cue,nde,loader,midi,tak,wma,fix`, `--arch x86|x64|both`, `--silent`).

> **Примечание:** при использовании экспериментальных компонентов (`nde.dll` или x64-загрузчика `gen_bigclock2.dll`) отключите Crash Reporter в WACUP, чтобы не отправлять сторонние крэш-репорты разработчику WACUP.

## Поддержка x86 и x64

- **WACUP 32-bit (`C:\Program Files (x86)\WACUP\wacup.exe`)**: полная поддержка и сквозная проверка внутри живого WACUP (`build\x86\in_cuesheet.dll`, `build\x86\nde.dll`).
- **WACUP 64-bit (`C:\Program Files\WACUP\wacup.exe`)**: полная поддержка и сквозная проверка внутри 64-битного WACUP через загрузчик сторонних плагинов (`build\x64\gen_bigclock2.dll`, `build\x64\in_cuesheet.dll`, `build\x64\nde.dll`) с точным соблюдением бинарного ABI WACUP x64 (`In_Module` 304 байта с объединённым `Pause(int)` и UTF-16LE `FileExtensions`, `itemRecordW` 192 байта и интеграция с Медиатекой через `IPC_GETWND(4)`).

---

## 1. Входной плагин CUE Sheet (`in_cuesheet.dll`)

### Возможности
- **Полноценный парсер `.cue` (`src/cue_parser.cpp`)**
  - Кодировки: UTF-8 (с BOM и без), UTF-16 LE/BE и автоматический fallback на ANSI (`CP_ACP`, например Windows-1251 / Windows-1252).
  - Поддержка однофайловых и многофайловых `.cue`, полей `TITLE`, `PERFORMER`, `SONGWRITER`, `CATALOG`, `ISRC`, `PREGAP`, `POSTGAP`, `INDEX 00`/`01`, `REM GENRE`/`DATE`/`DISCID`/`COMMENT`/`DISCNUMBER`/`TOTALDISCS`/`ALBUMARTIST`/`REPLAYGAIN_*`, пропуск не-AUDIO дорожек.
  - Умный поиск исходного аудиофайла (корректная обработка двойных пробелов в именах и автоматическая подстановка `.flac`/`.wv`/`.ape`/`.mp3` и др., если в `.cue` указан `.wav`).
- **Нативное посэмпловое декодирование WavPack (`src/wv_decoder.cpp` + `third_party/wavpack/`)**
  - Статически слинкованная **libwavpack 5.8.1** с Unicode-чтением (`CreateFileW`), точной перемоткой `WavpackSeekSample64`, чистым PCM-выводом (в обход soft-clipper и джиттера перемотки `in_wv.dll`), поддержкой lossless, hybrid (`.wvc`), 32-bit float и DSD/PCM (x86 и x64).
- **Посэмпловое декодирование FLAC (`src/flac_decoder.cpp`)**
  - Прямое использование штатной `libflac.dll` из WACUP для точных границ треков и перемотки (16-bit и 24-bit PCM).
- **Посэмпловое декодирование MP3/MP2/MP1 (`src/mp3_decoder.cpp`)**
  - Прямое использование штатной `mpg123.dll` из WACUP (x86 и x64) с Unicode `CreateFileW`, поддержкой LAME gapless и полным сканированием таблицы фреймов (`mpg123_scan`) для точных границ треков на CBR/ABR/VBR-образах.
- **Посэмпловое декодирование Ogg Vorbis (`src/ogg_decoder.cpp`)**
  - Прямое использование штатной `libvorbis.dll` из WACUP (x86 и x64) с Unicode-колбэками (`ov_open_callbacks`) и точной перемоткой `ov_pcm_seek`.
- **Посэмпловое декодирование Ogg Opus (`src/opus_decoder.cpp`)**
  - Прямое использование штатной `libopus.dll` из WACUP (x86 и x64) с полным разбором RFC 7845 (`OggS` / `OpusHead` / `OpusTags`), `pre_skip` и EOS-обрезкой, `output_gain`, бинарным поиском страниц `OggS` с pre-roll 80 мс и поддержкой multistream (>2 каналов).
- **Посэмпловое декодирование PCM/IEEE-float WAV (`src/wav_decoder.cpp`)**
  - Прямое декодирование без внешних зависимостей и мгновенная (`< 1 мс`) посэмпловая перемотка для 8/16/24/32-bit PCM, 32/64-bit IEEE float, `WAVE_FORMAT_EXTENSIBLE` и RF64 (x86 и x64) с fallback на `in_wave.dll` для сжатых WAV-кодеков.
- **Посэмпловое декодирование TTA1 / True Audio (`src/tta_decoder.cpp`)**
  - Встроенный декодер TTA1 без внешних зависимостей (8/16/24-bit, моно/стерео/многоканал, пропуск ID3v2, проверка CRC-32) с использованием seek-таблицы кадров TTA1 (x86 и x64).
- **Посэмпловое декодирование TAK (`src/tak_decoder.cpp`)**
  - Динамическая загрузка официальной `tak_deco_lib.dll` Томаса Бекера (x86 и x64, лежит в `build\{x86,x64}\tak_deco_lib.dll` и автоматически копируется рядом с `in_cuesheet.dll` скриптами `install.bat` / `install.ps1`).
- **Нативное декодирование WMA (`src/wma_decoder.cpp`) и универсальный fallback (`src/wacup_decoder.cpp`)**
  - Остальные форматы (`.ape`, `.m4a`/`.mp4` AAC и ALAC, `.mpc`, `.shn`, `.dsf`/`.dsd` и др.) делегируются загруженным `in_*.dll` WACUP через `winampGetExtendedRead_*`.
- **Авторазворачивание плейлиста и кросс-форматная дедупликация (`src/playlist_hook.cpp`)**
  - Открытие или перетаскивание `.cue` автоматически разворачивает его в виртуальные треки `<path>.cue#NN.cue` (с сохранением обратной совместимости со старыми плейлистами формата `cue://NN|<path>`).
  - При перетаскивании папки с `.cue` и исходным образом убирает дублирующий целый аудиофайл, а при повторном добавлении того же альбома в другом формате заменяет старые треки в плейлисте без дублей.
- **Интеграция с Медиатекой и синхронизация альбомов (`src/ml_integration.cpp`, `src/album_sync.h`)**
  - **Медиатека -> Плейлисты (`ml_playlists`)**: импорт `.cue` как управляемых UTF-8 плейлистов `.m3u8`.
  - **Медиатека -> Локальная медиатека -> Аудио (`ml_ll`)**: добавление треков `.cue` с полными метаданными в `library.dat` и удаление дублей целых образов.
  - **Кросс-форматная дедупликация одиночных файлов и автосинхронизация Playlist Editor**: автоматически убирает дубли одного и того же трека/альбома в разных форматах (например, FLAC/MP3/WAV), оставляя последнюю воспроизведённую версию, подстраховывает пропуски автодобавления `ml_ll` при включённом `autoaddplays` и синхронизирует окно *Playlist Editor* со всеми уникальными треками альбома без прерывания воспроизведения (обе функции настраиваются в окне *Configure*).
- **Бесшовное (gapless) воспроизведение и ExtendedRead (`src/in_cuesheet.cpp`, `src/dialogs.cpp`)**
  - Истинный посэмпловый gapless-переход между смежными треками одного образа (без переоткрытия декодера, seek и сброса `outMod`).
  - Экспорт `winampGetExtendedFileInfoW`, `winampGetExtendedRead_openW` / `openW_float`, окно настроек (*Configure*) и диалог информации о треке (`Alt+3`).

### Установка `in_cuesheet.dll`

Запустите `.\install.bat` (или `.\install.ps1 -Arch auto|x86|x64|both`):
- WACUP 32-bit: `build\x86\in_cuesheet.dll` (+ `tak_deco_lib.dll`) -> `C:\Program Files (x86)\WACUP\Plugins\`
- WACUP 64-bit: `build\x64\in_cuesheet.dll` (+ `tak_deco_lib.dll`) -> `C:\Program Files\WACUP\Plugins\`

> Примечание: в **портативном режиме** (`portable=1`) включите **Preferences -> Advanced -> Portable Mode -> Allow 3rd party plug-ins**.

---

## 2. SQLite-прослойка для NDE (`nde.dll`)

Заменяет штатный файловый движок NDE (`nde.dll`) на встроенный **SQLite 3.54.1** (`nde_sqlite/` + `third_party/sqlite/`):

- **Полная совместимость по ABI**: все 75 ординалов WACUP и 19 именованных экспортов, общая куча `winamp.dll` для `ndestring` / `itemRecordW` (`@181..@183`), без внешних runtime-DLL.
- **Полный движок NDE-запросов**: компиляция выражений NDE (`AND`/`OR`/`&`/`|`, `NOT`/`!`, `=`/`!=`/`<`/`<=`/`>`/`>=`, `HAS`/`NOTHAS`/`BEGINS`/`ENDS`/`LIKE`/`BEGINSLIKE`, `ISEMPTY`/`ISNOTEMPTY`, `extension`, `$year`, `MM:SS`, относительные и абсолютные даты `[...]`) в параметризованный SQL с покрывающими B-tree индексами (`COLLATE NOCASE`) и полным Unicode-сворачиванием регистра (`NDE_NOCASE`).
- **Стандартный формат SQLite 3**: каждый `.dat`-файл (`library.dat`, `history.dat` и др.) — это обычная база SQLite 3 в режиме WAL с таблицами `nde_columns`, `nde_indexes`, `nde_records` и читаемым SQL-представлением `nde_view`, которую можно открыть в DB Browser for SQLite, `sqlite3` или Python (`PRAGMA integrity_check = ok`).
- **Автоматическая миграция и резервные копии**: при первом открытии существующей базы NDE v1 (`NDETABLE`) или сжатой WACUP v2 (`NDETBLv2`) исходники автоматически сохраняются рядом как `*.nde_bak`, а все колонки, индексы и записи переносятся в SQLite.
- **Опциональное логирование**: переменная окружения `WACUP_NDE_LOG=<путь>` включает лог открытия баз, миграций и SQL-ошибок.

### Установка и откат `nde.dll`

Полностью закройте WACUP, затем выполните:
```powershell
.\install_nde.bat            # Сохраняет штатную nde.dll -> nde.orig.dll и ставит SQLite nde.dll
.\install_nde.bat -Restore   # Возвращает штатную nde.dll из nde.orig.dll
```

> **После обновления WACUP:** установщик WACUP перезаписывает `nde.dll` штатной версией. Используйте `.\protect_wacup.bat` (раздел 7 ниже) для защиты и автовосстановления плагинов при обновлении, либо повторно запустите `.\install_nde.bat` **до** запуска обновлённого WACUP, если базы `library.dat` / `history.dat` уже переведены в формат SQLite.

---

## 3. Загрузчик сторонних x64-плагинов для WACUP (`gen_bigclock2.dll`)

Позволяет загружать **нативные 64-битные сторонние плагины** (`in_*.dll`, `gen_*.dll`, `out_*.dll`, `ml_*.dll`) в 64-битных сборках WACUP без модификации и патчинга `wacup.exe` или `Winamp.dll` (`dsp_*.dll` и `vis_*.dll` WACUP уже сканирует самостоятельно):

- **Слот запуска без патчинга**: устанавливается как `Plugins\gen_bigclock2.dll` — встроенный необязательный слот General Purpose в `Winamp.dll` x64, который WACUP загружает автоматически при старте (и автоматически пропускает в Безопасном режиме / Safe Mode).
- **Устойчивый к обновлениям динамический поиск (`x64_loader/pe_inspector.h`)**: находит 4 внутренних загрузчика `Winamp.dll` (`LoadSingleInputPlugin`, `LoadSingleGenPlugin`, `LoadSingleOutPlugin`, `LoadSingleMlPlugin`) и `GetInModulesVector` динамически в памяти через анализ PE-секций `.rdata`/`.text`/`.pdata` — без захардкоженных RVA-смещений.
- **Безопасная проверка PE32+ до загрузки**: проверяет каждый DLL-файл в режиме только чтения до вызова `LoadLibrary` — корректно пропускает штатные DLL WACUP, 32-битные x86-плагины (без всплывающих окон с ошибками), вспомогательные библиотеки без экспортов Winamp и повреждённые файлы.
- **Полная регистрация типов файлов (`x64_loader/x64_plugin_loader.cpp`)**:
  - Автоматически конвертирует классическую узкую ANSI-строку `In_Module::FileExtensions` в UTF-16LE (который WACUP x64 требует в *Open file(s)*, `IPC_GET_EXTLISTW`, сканировании папок, drag-and-drop и *Preferences -> File Types*).
  - Перемещает загруженные сторонние входные плагины в начало `in_modules`, чтобы их форматы отображались и в **All supported types**, и в выпадающем списке форматов диалога **Open file(s)**.
- **Встроенный интерфейс настройки**: откройте **Preferences -> Plug-ins -> General Purpose -> x64 3rd-Party Plug-in Loader -> Configure**, чтобы включать/отключать категории, просматривать найденные DLL и зарегистрированные типы файлов, отключать отдельные плагины или нажать **Scan & Load Now** для подгрузки новых x64-плагинов без перезапуска WACUP.

### Установка и удаление `gen_bigclock2.dll`

Полностью закройте WACUP, затем выполните:
```powershell
.\install_x64_loader.bat            # Устанавливает build\x64\gen_bigclock2.dll -> C:\Program Files\WACUP\Plugins\
.\install_x64_loader.bat -Uninstall # Удаляет gen_bigclock2.dll
```

> **Примечание:** 32-битные (x86) плагины физически не могут работать в 64-битном процессе и безопасно пропускаются. В **портативном режиме** (`portable=1` в `paths.ini`) задайте `no_plugins=0` в секции `[Winamp]` файла `winamp.ini` (обычная установка в `C:\Program Files\WACUP` работает «из коробки»). После обновления 64-битного WACUP установщик может перезаписать существующий `Plugins\gen_bigclock2.dll` штатной копией `gen_bigclock.dll` — используйте `.\protect_wacup.bat` (раздел 7) или запустите `.\install_x64_loader.bat` ещё раз (динамический поиск адресов автоматически подстроится под новый `Winamp.dll`).

---

## 4. Отдельный MIDI-синтезатор (`in_midisynth.dll`)

Нативный **x86** и **x64** входной MIDI-плагин (`midi_plugin/` + MIT-библиотека `third_party/tsf/tsf.h`), полностью независимый от `in_cuesheet.dll`:

- **Поддерживаемые форматы (`midi_plugin/midi_parser.cpp`)**: Standard MIDI File (SMF 0/1/2: `.mid`, `.midi`, `.kar`, `.smf`) и RIFF MIDI (`.rmi`, `.rmid`) с многодорожечной картой темпов, SMPTE/PPQN-таймингом, SysEx (GM/GM2/GS/XG сброс и Master Volume), тегами RIFF `INFO` и метаданными Karaoke `@T` / Lyrics.
- **Гибридный двухдвижковый синтез**:
  - **Программный PCM-синтезатор (по умолчанию — `midi_plugin/synth_engine.cpp` + `midi_plugin/dls_loader.cpp`)**: рендерит стерео-PCM напрямую в выходной плагин WACUP (`outMod`), благодаря чему работают эквалайзер, громкость/баланс, DSP, *Waveform Seeker*, визуализации и *Format Converter*. Поддерживает любые `.sf2` SoundFont-банки, содержит встроенный конвертер **DLS → SF2** в памяти с автоматическим подхватом штатного Windows `gm.dls` (235 пресетов Roland GS + ударные) без дополнительной настройки, плюс отключаемый стерео-реверб и мягкий лимитер.
  - **Системный Windows MIDI Out (`midi_plugin/winmm_midi.cpp`)**: опциональный вывод через `winmm.dll` напрямую в Microsoft MIDI Mapper, Microsoft GS Wavetable Synth, CoolSoft VirtualMIDISynth или любой внешний/виртуальный MIDI-порт с масштабированием громкости и точной паузой/перемоткой.
- **Точная перемотка, `ExtendedRead` и автодобавление в Медиатеку (`midi_plugin/in_midisynth.cpp`, `midi_plugin/midi_dialogs.cpp`)**: при перемотке проигрывает всю историю состояний (Program Change, Bank Select, CC, Pitch Bend, SysEx) до целевой точки; экспортирует `winampGetExtendedFileInfoW` и `winampGetExtendedRead_openW`/`openW_float` (всегда рендерит PCM, даже если для воспроизведения выбран WinMM); автоматически добавляет все MIDI-треки из текущего *Playlist Editor* в Локальную медиатеку (`ml_ll`, отключается в *Configure*), чтобы целый альбом/папка сразу открывались целиком; имеет нативные Win32-окна *Configure* и `Alt+3`.

### Установка и удаление `in_midisynth.dll`

Полностью закройте WACUP, затем выполните:
```powershell
.\install_midi.bat            # Ставит x86 и x64 in_midisynth.dll; отключает старый x86 in_midi.dll -> in_midi.dll.off
.\install_midi.bat -Uninstall # Удаляет in_midisynth.dll и возвращает x86 in_midi.dll
```

> **Примечание:** в 64-битном WACUP должен быть установлен загрузчик `gen_bigclock2.dll` (`.\install_x64_loader.bat`), чтобы WACUP загружал сторонние x64-плагины и автоматически ставил `in_midisynth.dll` выше AdPlug (`in_addanotherplug.dll`).

---

## 5. Отдельный декодер TAK (`in_takdeco.dll`)

Нативный **x86** и **x64** Unicode-плагин для `.tak` (`tak_plugin/`) на базе официального **TAK 2.3.3 SDK** Томаса Бекера (`tak_deco_lib.dll`), полностью независимый от `in_cuesheet.dll`:

- **Полноценное декодирование TAK 2.3.3 (`tak_plugin/tak_api.cpp`, `tak_plugin/tak_player.cpp`)**: собственный Unicode-поток (`CreateFileW`) с поддержкой кириллицы в путях, 8/16/24-bit моно/стерео/многоканальный PCM, посэмпловая перемотка, 24-битный вывод с автоматическим откатом на 16 бит, если активный `outMod` не принимает 24-bit PCM, даунконверсия 24→16 бит для плагинов визуализации (`SAAddPCMData`/`VSAAddPCMData`), отображение текущего битрейта фреймов и настраиваемый пропуск повреждённых кадров / CPU SIMD-оптимизации.
- **Чтение и атомарное редактирование UTF-8 APEv2-тегов (`tak_plugin/apev2_tag.cpp`, `tak_plugin/tak_dialogs.cpp`)**: чтение APEv2 через официальный `tak_SSD_GetAPEv2Tag` с разбором `Track`/`Disc` (`N/Total`), ReplayGain и отчётом `lossless=1` / `samplerate` / `bitrate` / `formatinformation`; экспорт `winampGetExtendedFileInfoW`, `winampSetExtendedFileInfoW` и `winampWriteExtendedFileInfo` (с корректным `In_Module::wacup_flags` для WACUP x64) для нативного сканирования Медиатекой и безопасного редактирования тегов с сохранением нетронутых/бинарных полей (включая обложки), плюс нативные Win32-окна *Configure* и `Alt+3` (информация о треке и редактор APEv2).
- **Поддержка `ExtendedRead` (`tak_plugin/in_takdeco.cpp`)**: экспорт `winampGetExtendedRead_openW`, `winampGetExtendedRead_openW_float` (32-bit IEEE float), `_getData`, `_setTime` и `_close` для *Waveform Seeker*, *ReplayGain Scanner* и *Format Converter*.

### Установка и удаление `in_takdeco.dll`

Полностью закройте WACUP, затем выполните:
```powershell
.\install_tak.bat            # Ставит x86 и x64 in_takdeco.dll + tak_deco_lib.dll; отключает старый ANSI x86 in_tak.dll -> in_tak.dll.off
.\install_tak.bat -Uninstall # Удаляет in_takdeco.dll и возвращает старый x86 in_tak.dll
```

> **Примечание:** в 64-битном WACUP должен быть установлен загрузчик `gen_bigclock2.dll` (`.\install_x64_loader.bat`), чтобы 64-битный WACUP загружал сторонние x64-плагины.

---

## 6. Отдельный декодер WMA на Media Foundation (`in_mfwma.dll`)

Нативный **x86** и **x64** входной плагин для `.wma` (`wma_plugin/`) на базе **Windows Media Foundation**, полностью без DirectShow и `quartz.dll`:

- **Декодирование через Media Foundation (`wma_plugin/wma_mf_decoder.cpp`)**: поддержка WMA Standard, WMA Pro (24-bit и многоканал с опциональным стерео-даунмиксом и автоматическим fallback), WMA Lossless (`lossless=1`, 16/24-bit PCM) и WMA Voice, посэмпловая перемотка с pre-roll по ключевым кадрам ASF и строгая изоляция COM в одном потоке декодирования.
- **Быстрый ASF-парсер и редактор тегов (`wma_plugin/asf_tag.cpp`, `wma_plugin/wma_dialogs.cpp`)**: прямое чтение ASF-заголовков (File Properties, Stream Properties, Content Description, Extended Content Description, Header Extension Metadata / Metadata Library, включая обложки `WM/Picture` и ReplayGain) за `< 0.1 мс` без запуска COM/MF при сканировании Медиатеки; редактирование тегов через Windows Shell `IPropertyStore` (`winampSetExtendedFileInfoW` / `winampWriteExtendedFileInfo` + диалог `Alt+3`).
- **Автоматический приоритет над `in_what.dll` и `ExtendedRead` (`wma_plugin/in_mfwma.cpp`)**: загружается и ставится в начало списка входных модулей WACUP x64 загрузчиком `gen_bigclock2.dll` (не затрагивая `in_what.dll` для видеоформатов); экспортирует 64-битные `intptr_t*` `winampGetExtendedRead_openW` и `_openW_float`.

### Установка и удаление `in_mfwma.dll`

Полностью закройте WACUP, затем выполните:
```powershell
.\install_wma.bat            # Ставит x86 и x64 in_mfwma.dll -> WACUP\Plugins\
.\install_wma.bat -Uninstall # Удаляет in_mfwma.dll
```

> **Примечание:** для 64-битного WACUP требуется установленный загрузчик `gen_bigclock2.dll` (`.\install_x64_loader.bat`). В 32-битном WACUP `in_mfwma.dll` идёт раньше `in_what.dll` по алфавиту и автоматически перехватывает `.wma`.

---

## 7. Отдельный плагин исправлений багов WACUP (`gen_wacupfix.dll`)

Нативный **x86** и **x64** General Purpose плагин (`wacup_fixes/gen_wacupfix.cpp`), выносящий фиксы багов оригинального WACUP в отдельную DLL (работает как вместе с `in_cuesheet.dll`, так и полностью автономно; настраивается в *Preferences → Plug-ins → General Purpose → Configure* со счётчиками срабатываний):

- **Фикс зависания дерева разделов Медиатеки (`fix_ml_tree_freeze`)**: закрывает зависшую блокировку перерисовки `SkinnedTreeCtrl::LockRedraw()`, когда `COMCTL32!TV_Expand` завершается после `TVN_ITEMEXPANDINGW` без отправки `TVN_ITEMEXPANDEDW`, из-за чего левое дерево (`SysTreeView32`) переставало кликаться до перезапуска.
- **Фикс зависших путей вместо заголовков в Playlist Editor (`fix_playlist_titles`)**: находит видимые строки с пустыми заголовками из-за сбитого курсора фонового сканера `Winamp.dll` или пропусков при конкуренции за `TryEnterCriticalSection` (учитывает настройку `riol=2`) и перезапускает чтение через адресный `IPC_REFRESHPLCACHE`.
- **Фикс автодобавления треков в Медиатеку и немедленного обновления UI (`fix_ml_autoadd`)**: сразу обновляет видимый список Медиатеки, когда `ml_ll.dll` пропустил обновление из-за выбранного другого альбома, канонизирует короткие 8.3-пути (`IPC_PLAYING_FILE` vs `IPC_PLAYING_FILEW`) и восстанавливает потерянные при переключении треков уведомления `Winamp.dll` через `ML_IPC_DB_ADDORUPDATEFILEW` + `ML_IPC_DB_UPDATEITEMW` (`playcount=1`, `lastplay=now`, без затирания тегов и обложек; уважает `autoaddplays=0` и явные удаления `ML_IPC_DB_REMOVEITEMW`).

### Установка и удаление `gen_wacupfix.dll`

Полностью закройте WACUP, затем выполните:
```powershell
.\install_wacupfix.bat            # Ставит x86 и x64 gen_wacupfix.dll -> WACUP\Plugins\
.\install_wacupfix.bat -Uninstall # Удаляет gen_wacupfix.dll
```

> **Примечание:** для 64-битного WACUP требуется установленный загрузчик `gen_bigclock2.dll` (`.\install_x64_loader.bat`).

---

## 8. Защита от перезаписи при обновлении WACUP (`protect_wacup.bat`)

Двухуровневая система защиты (`protect_wacup.bat`, `protect_wacup.ps1`, `wacup_guard_common.ps1`), предохраняющая `nde.dll`, `Plugins\gen_bigclock2.dll` (x64), `in_cuesheet.dll`, `in_midisynth.dll`, `in_takdeco.dll`, `tak_deco_lib.dll`, `in_mfwma.dll` и `gen_wacupfix.dll` от тихой перезаписи при обновлениях WACUP x86 и x64:

- **Уровень 1 — NTFS-блокировка записи и удаления (независимо от языка Windows)**: добавляет Deny-ACE на универсальный SID `*S-1-1-0`, сохраняя права *Read & Execute* и *ChangePermissions* — WACUP работает штатно, прямая перезапись файлов блокируется, а снятие блокировки всегда проходит чисто.
- **Уровень 2 — эталонное хранилище (Golden Vault) и восстановление с проверкой ABI**: хранит эталонные копии и SHA-256 хеши в `%ProgramData%\WACUP_PluginGuard\{x86,x64}\` (`manifest.json` + `guard.log`). При восстановлении после обновления (включая переустановку через `MoveFileEx`) автоматически проверяет ABI нового `Winamp.dll` x64 через `build\x64\test_x64_loader.exe`, проверяет таблицу экспортов новой штатной `nde.dll`, архивирует свежую штатную `nde.dll` -> `nde.orig.dll`, восстанавливает перезаписанные/удалённые плагины, повторно отключает пересозданные старые x86 `in_midi.dll` / `in_tak.dll` -> `.off` и возвращает блокировку.
- **Прозрачная работа со всеми установщиками**: все 6 скриптов `install*.bat` / `install*.ps1` сами снимают NTFS-блокировку перед копированием новой сборки, обновляют копию в хранилище и возвращают блокировку обратно.

### Использование

```powershell
.\protect_wacup.bat                                  # Интерактивное меню
.\protect_wacup.bat -Lock                            # Сохранить эталоны в Vault и заблокировать DLL (x86 и x64)
.\protect_wacup.bat -Status                          # Проверка статуса, хешей и ABI нового Winamp.dll (только чтение)
.\protect_wacup.bat -Restore                         # Восстановление с проверкой ABI + архив nde.orig.dll + повторный Lock
.\protect_wacup.bat -Unlock                          # Снять NTFS-блокировку (для ручного обслуживания/удаления)
.\protect_wacup.bat -InstallerPath <WACUP_Setup.exe> # SafeUpdate: снять Lock -> запустить установщик -> проверить ABI -> восстановить -> Lock
.\protect_wacup.bat -InstallTask                     # Опционально: задача Планировщика Windows при входе в систему (Logon Auto-Guard)
.\protect_wacup.bat -RemoveTask                      # Удалить задачу Планировщика Windows
```

> **Совет:** можно просто **перетащить** файл установщика `WACUP_Preview_*.exe` мышкой прямо на `protect_wacup.bat` — автоматически запустится режим `SafeUpdate`.

---

## Сборка и тестирование

Укажите `WACUP_TOOLCHAIN_DIR` (либо передайте `-GxxX86Path` / `-GxxX64Path` на `g++.exe` из MinGW/w64devkit):

```powershell
# Сборка CUE Sheet плагина (x86 и x64) + модульные/живые тесты
.\build.ps1 -Arch all

# Сборка SQLite NDE-прослойки (x86 и x64) + автономный набор тестов NDE
.\build_nde.ps1 -Arch all

# Сборка загрузчика сторонних x64-плагинов + модульные тесты
.\build_x64_loader.ps1

# Сборка отдельного MIDI-синтезатора (x86 и x64) + модульные/ABI-тесты
.\build_midi.ps1 -Arch all

# Сборка отдельного TAK-декодера (x86 и x64) + модульные/ABI-тесты
.\build_tak.ps1 -Arch all

# Сборка отдельного WMA-декодера (x86 и x64) + модульные/ABI-тесты
.\build_wma.ps1 -Arch all

# Сборка отдельного плагина исправлений багов WACUP (x86 и x64) + модульные/ABI-тесты
.\build_wacupfix.ps1 -Arch all

# Упаковка всех 15 x86/x64 DLL в автономный GUI/CLI установщик WACUP_Plugins_Setup.exe
.\build_installer.ps1
```

Результаты сборки:
- `WACUP_Plugins_Setup.exe` (автономный однофайловый GUI/CLI установщик со всеми 15 сжатыми x86/x64 DLL)
- `build\{x86,x64}\in_cuesheet.dll`, `tak_deco_lib.dll`, `test_cuesheet.exe`, `test_live_wacup.exe`
- `build\{x86,x64}\nde.dll`, `test_nde_sqlite.exe`
- `build\x64\gen_bigclock2.dll`, `test_x64_loader.exe`
- `build\{x86,x64}\in_midisynth.dll`, `test_midisynth.exe`
- `build\{x86,x64}\in_takdeco.dll`, `tak_deco_lib.dll`, `test_takdeco.exe`
- `build\{x86,x64}\in_mfwma.dll`, `test_mfwma.exe`
- `build\{x86,x64}\gen_wacupfix.dll`, `test_wacupfix.exe`
