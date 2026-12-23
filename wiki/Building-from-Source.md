# Сборка прошивки из исходников

Сборка полностью автоматизирована скриптом [build/build_firmware.sh](../build/build_firmware.sh) и выполняется в **WSL2 Ubuntu** (или нативном Linux x86_64) с кросс-компилятором `sh4-linux-gnu-gcc` и эмулятором `qemu-sh4` для криптографической верификации подписей родным бинарником MAG254 `/usr/bin/dsign`.

---

## 1. Требования к окружению сборки

1. **Пакеты Ubuntu:**
   ```bash
   sudo apt-get update
   sudo apt-get install -y gcc-sh4-linux-gnu binutils-sh4-linux-gnu mtd-utils \
       qemu-user gnupg1 bc python3 make git wget
   ```
2. **Патченный `musl 1.1.24` (SH4) в `/opt/sh4-musl`:**
   - **Критически важный патч для ядра STMicroelectronics `2.6.32.59_stm24`:** ядро MAG254 выставляет бит `AT_HWCAP = 0x0400` (`icbi`), который стандартный `musl 1.1.24` ошибочно интерпретирует как поддержку инструкции `cas.l`, что приводит к зависанию на SH4A/ST40.
   - В `musl` необходимо принудительно использовать реализацию атомарных операций **`__sh_cas_gusa`**.
3. **Статический `FFmpeg n4.4.5` (SH4) в `/opt/sh4-ffmpeg`:**
   - Собран с помощью `/opt/sh4-musl/bin/musl-gcc` (`--enable-static --disable-shared`), с включёнными `libavformat`, `libavcodec` (`h264`, `mjpeg`), `libavutil` (`md5`), `libswscale`, `rtsp`, `tcp`, `udp`, `rtp`.
4. **Базовая файловая система и заголовки `stbapi`:**
   - Официальный распакованный rootfs Infomir `0.2.18r24` в `/root/mag254-build/rootfs/0.2.18r24/rootfs-0.2.18r24/` (из него берутся подписанная секция ядра, `/home/default/libstbplayer.so`, системные драйверы STAPI и `/usr/bin/dsign`).
   - Заголовки `stbapi` в `/root/mag254-build/stbapi/`.
   - Открытый тестовый ключ подписи `STB_PUBLIC` (GPG1) в `/root/mag254-build/gnupg1-home`.

---

## 2. Запуск сборки

```bash
wsl -d Ubuntu -u root -- env IMG_VER=227 IMG_DESC=MAG254-DVRd-2.1.3 \
    bash /mnt/c/Users/dp/Documents/Kucoding/MAG254_DVRd/build/build_firmware.sh
```

### Этапы, выполняемые `build_firmware.sh`
1. **Кросс-компиляция SH4-бинарников:**
   - `mag-dvrd` (~2.9 МБ, статический `musl 1.1.24` + `FFmpeg 4.4.5`, stripped)
   - `mag-webd` (~130 КБ, статический `musl 1.1.24`)
   - `nanddump` (~65 КБ, статический `musl 1.1.24`)
   - `mag-hwplay` (~66 КБ, динамически слинкован с `libstbplayer.so` + `libc-2.10.2.so` через `crt_mag.S`)
   - Дымовой тест `mag-dvrd --help` и `nanddump --help` в `qemu-sh4`.
2. **Формирование облегчённого rootfs (~62 МБ до сжатия → ~33 МБ JFFS2):**
   - Удаляются Qt, WebKit, браузер, тяжёлые порталы и ненужные демоны (`S40uPnP` / `djmount`, удалённый `syslogd -R`).
   - Накладывается `src/rootfs-overlay/` и установленные бинарники.
3. **Извлечение официальной подписанной секции ядра `0.2.18r24` (`3 632 135` байт).**
4. **Упаковка JFFS2 (`mkfs.jffs2`, little-endian, `-e 0x20000 -s 0x800`) и подпись OpenPGP v3 (SHA-1).**
5. **Сборка и глобальная подпись итогового `output/imageupdate` (~36 МБ).**
6. **Криптографическая проверка всех 3 подписей** (`KERNEL_SECTION`, `ROOTFS_SECTION`, `GLOBAL_IMAGE`) родным SH4-бинарником `/usr/bin/dsign -c` через `qemu-sh4` (`Good digital signature!`).
7. **Экспорт в `output/` и генерация `output/SHA256SUMS.txt`.**

---

## 3. Быстрая отладка на живой приставке без перепрошивки NAND

Во время разработки пересобирать весь `imageupdate` не обязательно — достаточно обновить один бинарник `mag-dvrd` по SSH и мягко перезапустить сервис:
```sh
scp mag-dvrd root@<IP>:/usr/local/bin/mag-dvrd.new
ssh root@<IP> "chmod 755 /usr/local/bin/mag-dvrd.new && mv -f /usr/local/bin/mag-dvrd.new /usr/local/bin/mag-dvrd && killall -TERM mag-dvrd"
```
