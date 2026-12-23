# MAG254-DVRd

> **Кастомная облегчённая Linux-прошивка и аппаратный видеоклиент для телеприставки Infomir MAG254 (STiH207 / SH4) для круглосуточного просмотра 4 камер видеонаблюдения (DVRIP / RTSP) с переключением с пульта ДУ.**

[![Target](https://img.shields.io/badge/Target-Infomir%20MAG254%20(STiH207)-blue.svg)](#технические-характеристики)
[![Arch](https://img.shields.io/badge/Arch-SH4%20%2F%20ST40%20650MHz-orange.svg)](#архитектура)
[![Protocols](https://img.shields.io/badge/Protocols-XM%20DVRIP%20%2B%20RTSP-green.svg)](wiki/Protocols-DVRIP-and-RTSP.md)
[![Version](https://img.shields.io/badge/Firmware-v2.1.4%20(Ver%20228)-brightgreen.svg)](#возможности)

---

## О проекте

**MAG254-DVRd** превращает старую IPTV-приставку **Infomir MAG254** (SoC STMicroelectronics **STiH207**, SH4 650 МГц, 512 МБ RAM, Linux `2.6.32.59_stm24`) в автономный, быстрый и стабильный **4-канальный монитор видеонаблюдения** без вскрытия корпуса и без модификации загрузчика U-Boot.

Из штатной прошивки (`72 МБ`) полностью вырезан тяжёлый Qt/WebKit-портал — итоговый образ `imageupdate` занимает **~36 МБ**, грузится напрямую в клиент видеонаблюдения и задействует **оба аппаратных H.264-декодера STVID** процессора STiH207.

---

## Возможности

- **Гибридный квадратор 2×2 без рамок и мерцания (`1080p` HDMI):**
  - **2 аппаратных декодера (`STVID[0]` + `STVID[1]`)** для камер 1 и 2 (~2.7% суммарной загрузки CPU!).
  - **2 оптимизированных программных декодера (FFmpeg 4.4.5 + BT.601 LUT)** для камер 3 и 4 с оффскрин-композитингом в RAM (`s_tile_buf`) и атомарным `memcpy` в `/dev/fb0` — нулевое мерцание и полная частота кадров потоков DVR (**22+ / 12+ / 13+ / 12+ fps** на реальном XM DVR).
- **Бесшовный переход в полноэкранный HD (`1280×720` → `1920×1080`):**
  - **Мгновенный старт (~0.3 мс – 1.0 с):** сначала на вспомогательном `STVID[1]` (`AUX_VID`) моментально разворачивается SD-превью из локального GOP-кэша.
  - **Фоновый апгрейд до чёткого HD (~2.8–3.0 с):** в это же время основной аппаратный декодер **`STVID[0]` (`MAIN_VID`)** с полным вьюпортом `1920×1080` (без аппаратной децимации) синхронизируется по 3-ступенчатому захвату чистого свежего IDR-кадра (без зелёных артефактов) и плавно перехватывает экран.
  - **Плавный фреймрейт без рывков:** локальный MPEG-TS UDP-мультиплексор (`ts_mux.h`) с запасом декодирования `PTS = PCR + 200 мс` и включённой аппаратной синхронизацией `STCLKRV` (`PCR=1`) адаптируется к реальному FPS видеорегистратора.
- **Нативный протокол XM/Xiongmai DVRIP (Sofia TCP:34567) + универсальный RTSP:**
  - Встроенный клиент [dvrip.h](src/dvr-viewer/dvrip.h) подключается к регистраторам XM/Xiongmai за **~20–60 мс** и получает первый полный I-кадр `1280×720` за **~150 мс**.
  - Полная поддержка стандартного **RTSP (TCP/UDP)** для камер и регистраторов **Hikvision**, **Dahua/Imou**, **XM**, **MediaMTX** и любых других источников H.264/MJPEG.
- **Управление с штатного ИК-пульта ДУ + Веб-интерфейс (`:8080`) + SSH (`:22`):**
  - Веб-панель с виртуальным пультом, live-статистикой FPS/кодеков и готовыми шаблонами URL.
  - Безопасная прошивка во второй банк NAND (**Dual-Bank `NAND` / `NAND2`**) + встроенный `/usr/bin/nanddump` для полных резервных копий.

---

## Архитектура

```mermaid
flowchart LR
    DVR["DVR / IP-камеры<br/>DVRIP (TCP:34567) / RTSP (554)"] -->|"4 потока (Sub + Main)"| DVRD["mag-dvrd<br/>(musl 1.1.24 + FFmpeg 4.4.5)"]
    DVRD -->|"Cam 3 & 4 (SW + BT.601 LUT)<br/>Off-screen RAM composite"| FB["/dev/fb0<br/>OSD + SW тайлы (720×576)"]
    DVRD -->|"MPEG-TS over UDP<br/>127.0.0.1:15000 / 15001<br/>(PAT/PMT/PES/PCR, +200ms PTS)"| HWPLAY["mag-hwplay<br/>(glibc 2.10.2 + libstbplayer.so)"]
    HWPLAY -->|"STVID[0] MAIN_VID<br/>(Cam 1 / Fullscreen HD)"| HDMI["STiH207 Video Mixer<br/>HDMI 1920×1080"]
    HWPLAY -->|"STVID[1] AUX_VID<br/>(Cam 2 / Instant SD preview)"| HDMI
    FB -->|"Alpha-blended OSD<br/>(прозрачные окна под HW)"| HDMI
    IR["ИК-пульт (/dev/lircd)"] --> DVRD
    WEB["mag-webd (:8080)"] -->|"FIFO /ram/run/mag-dvrd.cmd"| DVRD
```

Подробное техническое описание устройства всех компонентов — в [Wiki: Архитектура](wiki/Architecture.md).

---

## Управление с пульта ДУ

| Кнопка пульта | Действие |
|---|---|
| **Красная** / `1` | Камера 1 на весь экран (повторное нажатие → 2×2) |
| **Зелёная** / `2` | Камера 2 на весь экран (повторное нажатие → 2×2) |
| **Жёлтая** / `3` | Камера 3 на весь экран (повторное нажатие → 2×2) |
| **Синяя** / `4` | Камера 4 на весь экран (повторное нажатие → 2×2) |
| `BACK` / `EXIT` / `OK` / `MENU` / `0` | Возврат в сетку **2×2** |
| `LEFT` / `RIGHT` (`CH-` / `CH+`) | Предыдущая / следующая камера |
| `INFO` | Показать / скрыть OSD-подписи |
| `REFRESH` / `PLAY` | Перечитать `/etc/dvr.conf` и переподключить потоки |

---

## Быстрый старт: установка без вскрытия

У MAG254 два независимых банка NAND (**`NAND`** и **`NAND2`**), а загрузчик U-Boot не затрагивается. Прошивка через Bootloader Menu записывает образ в **неактивный банк**, сохраняя заводскую/операторскую прошивку в исходном банке для мгновенного отката.

### 1. Вход в Bootloader Menu
1. Отключите питание MAG254.
2. Зажмите кнопку **`Menu`** на пульте ДУ и подайте питание.
3. В синем меню запомните текущий `Boot Mode` (`NAND` или `NAND2`).

### 2. Прошивка образа `imageupdate`
- **По Ethernet (Multicast `MC Upgrade`):**
  1. Запустите на ПК мультикаст-сервер (например, встроенный [tools/mag_mcast_send.py](tools/mag_mcast_send.py) или Infomir `mcast`), раздав `Bootstrap` (порт `9000`) и `imageupdate` (порт `9001`).
  2. На приставке выберите **`Upgrade Tools` → `MC Upgrade`** и дождитесь автоматической перезагрузки.
- **Через USB-флешку (FAT32, задний порт):**
  ```powershell
  powershell -ExecutionPolicy Bypass -File tools\mag_usb_prep.ps1 -DriveLetter E
  ```
  Вставьте флешку в задний USB-порт → **`Upgrade Tools` → `USB Bootstrap`**.

### 3. Обязательный полный бэкап NAND
Сразу после первой загрузки снимите верифицированный дамп всех разделов `/dev/mtd0..mtd9` и переменных U-Boot (`fw_printenv`) в папку `backups/`:
```powershell
python tools\mag_backup.py --host <IP-приставки> --port 22 --user root --password mag254dvr
```

### 4. Настройка камер и DVR
Откройте в браузере **`http://<IP-приставки>:8080/`**:
- Укажите IP, логин и пароль видеорегистратора.
- Нажмите подходящий шаблон (**XM DVRIP (34567)**, **Hikvision**, **Dahua/Imou**, **XM RTSP**, **MediaMTX**) или введите 4 URL вручную.
- Нажмите **«Сохранить и применить»** — конфиг сохранится в `/etc/dvr.conf` и зеркалируется в энергонезависимый `/mnt/Userfs/dvr.conf`.

---

## Структура репозитория

```text
MAG254_DVRd/
├── src/
│   ├── dvr-viewer/          # Основной демон mag-dvrd (C, musl + FFmpeg 4.4.5)
│   │   ├── mag_dvrd.c       # Гибридный 2×HW + 2×SW движок, OSD, LIRC, FIFO, dual-HW HD upgrade
│   │   ├── dvrip.h          # Нативный клиент XM/Xiongmai DVRIP (Sofia TCP:34567)
│   │   ├── ts_mux.h         # Zero-dep H.264 Annex-B -> MPEG-TS UDP мультиплексор (PCR/PTS)
│   │   ├── config.c / .h    # Парсер и сохранение /etc/dvr.conf
│   │   └── font8x8.h        # Встроенный растровый шрифт OSD
│   ├── dvr-hwplay/          # Нативный помощник аппаратных декодеров STVID
│   │   ├── mag_hwplay.c     # Прямая работа с /home/default/libstbplayer.so (STVID[0] + STVID[1])
│   │   └── crt_mag.S        # Минимальный CRT-стаб для совместимости с glibc 2.10.2
│   ├── dvr-web/             # Лёгкий веб-сервер конфигурации и пульта (:8080)
│   │   └── mag_webd.c
│   ├── nanddump-tiny/       # Компактная утилита дампа NAND с обходом bad-блоков
│   │   └── mag_nanddump.c
│   └── rootfs-overlay/      # Файлы поверх rootfs (/etc/dvr.conf, dvr-launch.sh, dvr-ctl, sshd)
├── build/
│   └── build_firmware.sh    # Полный скрипт сборки, упаковки JFFS2 и подписи imageupdate (WSL2)
├── tools/
│   ├── mag_backup.py        # Верифицированный бэкап всех /dev/mtd* по SSH (MD5 + SHA-256)
│   ├── mag_mcast_send.py    # Python-сервер для прошивки через MC Upgrade
│   ├── mag_dhcp_tftp.py     # Локальный DHCP + TFTP сервер для MAG254
│   └── mag_usb_prep.ps1     # Подготовка USB-флешки для USB Bootstrap
├── wiki/                    # Подробная документация проекта (Wiki)
└── output/
    └── SHA256SUMS.txt       # Контрольные суммы собранных образов
```

---

## Документация (Wiki)

Подробные руководства и технические заметки доступны в разделе **[Wiki](wiki/Home.md)**:

1. **[Главная (Home)](wiki/Home.md)** — оглавление и обзор проекта.
2. **[Архитектура и аппаратные особенности STiH207](wiki/Architecture.md)** — двойной STVID, оффскрин-композитинг, MPEG-TS PCR/PTS, 3-этапный захват IDR, решение проблемы децимации `AUX_VID`.
3. **[Протоколы DVRIP и RTSP](wiki/Protocols-DVRIP-and-RTSP.md)** — реализация Sofia TCP:34567, сравнение задержек, форматы ссылок для популярных регистраторов.
4. **[Установка, бэкап и откат](wiki/Installation-and-Flashing.md)** — пошаговая прошивка по Ethernet/USB, Dual-Bank NAND, снятие и проверка дампов, восстановление стока.
5. **[Настройка и эксплуатация](wiki/Configuration-and-Usage.md)** — все параметры `/etc/dvr.conf`, веб-интерфейс, `dvr-ctl`, `1080p` HDMI, JSON-статус.
6. **[Сборка из исходников](wiki/Building-from-Source.md)** — настройка WSL2 Ubuntu, патч `musl 1.1.24` (SH4 GUSA), FFmpeg 4.4.5, подпись `STB_PUBLIC` и проверка `dsign`.
7. **[Диагностика и решение проблем](wiki/Troubleshooting.md)** — разбор логов, частые ошибки STAPI, сети и видеопотоков.

---

## Откат на исходную прошивку

- **Мгновенный откат:** Bootloader Menu → `Boot Mode` → переключить обратно на исходный банк (`NAND` / `NAND2`) → `Exit & Save`.
- **Полное восстановление заводской `0.2.18r24`:** прошить официальные `Bootstrap` + `imageupdate` через `USB Bootstrap` или `MC Upgrade`.
