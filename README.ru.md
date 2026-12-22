# ampr-emu-ng (форк для PS5 14.10)

> **English:** [README.md](README.md)
>
> Форк [quer3q/ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng), адаптированный под **PS5 14.10** (`AniketosHEN` + `kstuff-ng-14.10`), где `sceKernelMprotect` запрещает патчить `libkernel` и `.bss RX` (`0x8002000d EACCES`).

## Что изменено для 14.10

1. **Нефатальный fallback хуков (`crates/ampr-sys/src/rt/hook.rs`)** — при отказе `sceKernelMprotect` (`0x8002000d`) сохраняются оригинальные адреса функций `libkernel` и `module_start` возвращает `0` вместо падения с `0xa0020104 (PRX_PROCESS_STARTUP_FAILURE)`.
2. **Прямой экспорт всех 17 APR-функций (`exports.rs`, `tools/generate_payload_exports.py`)** — `libSceAmpr.sprx` экспортирует все 16 `sceKernelApr*` и `sceKernelWaitCommandBufferCompletion` напрямую (`exports=154`).
3. **Скрипт-патчер `tools/patch_eboot_apr.py`** — перенаправляет импорты `sceKernelApr*` в `eboot.bin` игры с `libkernel` на `libSceAmpr`, полностью обходя необходимость в `mprotect` и патчах ядра.
4. **Фоновый демон автопатчинга (`autopatch/ampr-autopatch.elf`)** — опциональный пейлоад для автозагрузки на PS5, который сам сканирует папки с играми **и образы `.exfat`** и автоматически подготавливает распакованные дампы `AMPRIDX3` (временно монтирует `.exfat` на запись через LVD + `exfatfs`, подменяет `fakelib/libSceAmpr.sprx`, патчит импорты `sceKernelApr*` в `eboot.bin`, чинит регистр `Il2cppUserAssemblies.prx`, делает бэкапы, корректно размонтирует и отправляет уведомления на экран).

## Автоматическая установка (`ampr-autopatch.elf`, рекомендуется)

Скачай `ampr-autopatch.elf` и `libSceAmpr.sprx` из раздела [Releases](https://github.com/Varringard/ampr-emu-ng/releases).

1. Скопируй `libSceAmpr.sprx` в `/data/ampr-autopatch/libSceAmpr.sprx` на PS5.
2. Скопируй `ampr-autopatch.elf` в `/data/AniketosHEN/payloads/ampr-autopatch.elf`.
3. Создай файл `/data/AniketosHEN/payloads/ampr-autopatch.elf.auto_start` с содержимым `1` (для автозапуска через AniketosHEN).
4. Запусти `ampr-autopatch.elf` один раз (или перезагрузи консоль).

Демон сканирует `/data/homebrew`, `/data/etaHEN/games`, `/mnt/usb0/homebrew`, `/mnt/usb1/homebrew`, `/mnt/ext0/homebrew` и `/mnt/ext1/homebrew` каждые 15 секунд (пропускает запакованные `.pak`/zstd/lz4 дампы, недокачанные файлы с `.part`/`.resume`, свежие файлы и `.exfat`-образы, которые сейчас смонтированы ShadowMount+ или `ps5upload`). Проверенные `.exfat` кэшируются в `/data/ampr-autopatch/seen_exfat.txt`, чтобы не монтировать их повторно. Бэкапы сохраняются как `eboot.bin.orig` и `libSceAmpr.sprx.orig` (за пределами `fakelib/`), лог пишется в `/data/ampr-autopatch/autopatch.log`.

## Ручная установка (для одной игры)

Скачай `libSceAmpr.sprx` и `patch_eboot_apr.py` из раздела [Releases](https://github.com/Varringard/ampr-emu-ng/releases).

1. **Подмени `fakelib/libSceAmpr.sprx` в папке игры на консоли:**
   - Сделай бэкап старого `<папка_игры>/fakelib/libSceAmpr.sprx` (вынеси **за пределы** `fakelib/`, например в `<папка_игры>/libSceAmpr.sprx.orig`).
   - Залей скачанный `libSceAmpr.sprx` в `<папка_игры>/fakelib/libSceAmpr.sprx`.
2. **Пропатчи `eboot.bin` игры на ПК:**
   - Скопируй `<папка_игры>/eboot.bin` с PS5 на ПК.
   - Запусти:
     ```sh
     python3 patch_eboot_apr.py /путь/к/eboot.bin
     ```
   - Скрипт сам найдёт нужный суффикс `libSceAmpr`, сохранит бэкап `eboot.bin.orig` и перенаправит все импорты `sceKernelApr*` (для предпросмотра есть флаг `--dry-run`).
   - Залей пропатченный `eboot.bin` обратно в `<папка_игры>/eboot.bin` на PS5 (оригинал держи как `eboot.bin.orig`).
3. **Запусти игру как обычно** через меню PS5 / ShadowMount+.

### Примечание по Castlevania: Belmont's Curse (`PPSA35399`)

- Проверено на PS5 **14.10** (`AniketosHEN` + `kstuff-ng-14.10` + `ShadowMount+`): игра стартует и работает без `mprotect` и без патчей ядра.
- В дампе DUPLEX есть баг регистра имени файла: нужно скопировать `<папка_игры>/Media/Modules/Il2cppUserAssemblies.prx` рядом как `<папка_игры>/Media/Modules/Il2CppUserAssemblies.prx` (с большой **`C`**), потому что `eboot.bin` грузит его с учётом регистра.

## Ограничения

- Способ работает из коробки для **распакованных дампов (`AMPRIDX3`)**, которым нужны только `sceKernelApr*`.
- **Запакованные дампы** (`.pak` / zstd / lz4) также требуют перехвата `open`/`stat`/`fstat`/`lseek`/`close` в `libkernel` — для них понадобится либо аналогичный редирект этих импортов, либо обновление `AniketosHEN` / `kstuff` с поддержкой `mprotect` на `libkernel` и `.bss RX`.
- Если на твоей прошивке обычные хуки `libkernel` работают, используй апстрим [quer3q/ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng).

## Сборка

```sh
PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk AMPR_MEM_REPORT=0 make -j$(nproc)
```

Готовый файл: `out/release/libSceAmpr.sprx`.

Сборка демона автопатчинга:

```sh
make -C autopatch PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
```

Готовый файл: `autopatch/ampr-autopatch.elf`.

## Благодарности

- [quer3q/ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng)
- [drakmor/ampr_emu](https://github.com/drakmor/ampr_emu)
- [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk)
- [AnyPS5](https://github.com/boykopovar/AnyPS5)

## Лицензия

GPL-3.0-or-later (`LICENSE`).
