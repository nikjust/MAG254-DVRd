# Установка, бэкап NAND и откат

Прошивка **MAG254-DVRd** устанавливается **без вскрытия корпуса и без UART/JTAG** штатными средствами загрузчика Infomir U-Boot.

---

## Принцип безопасности (Dual-Bank NAND)

Флеш-память MAG254 (256 МБ NAND) разделена на два независимых банка прошивок:
- **Банк 1 (`NAND`):** `mtd5` (Kernel) + `mtd6` (RootFS)
- **Банк 2 (`NAND2`):** `mtd7` (Kernel) + `mtd8` (RootFS)
- **Загрузчик:** `mtd0` (U-Boot) — **не перезаписывается**.
- **Пользовательские данные:** `mtd9` (`/mnt/Userfs`) — сохраняется между прошивками.

Когда вы прошиваете `imageupdate` через **Bootloader Menu**, загрузчик записывает новый образ в **противоположный (неактивный)** банк и переключает активный банк на него. Ваша старая прошивка остаётся полностью нетронутой в исходном банке.

---

## Шаг 1. Вход в Bootloader Menu

1. Подключите приставку к монитору/телевизору по HDMI и отключите питание.
2. Направьте ИК-пульт на приставку, **зажмите и удерживайте кнопку `Menu`**.
3. Подайте питание и держите `Menu` ~5–8 секунд до появления синего экрана **Bootloader Menu**.
4. Запишите текущее значение **`Boot Mode`** (`NAND` или `NAND2`) — оно пригодится для мгновенного отката.

---

## Шаг 2. Прошивка `imageupdate`

Выберите любой из трёх способов:

### Способ А — Ethernet Multicast (`MC Upgrade`, без USB-флешки)
1. Подключите MAG254 к ПК (напрямую или через свитч/роутер).
2. На приставке откройте **`Upgrade Tools` → `MC Upgrade`** — на экране появится мультикаст-адрес, например `224.50.0.100:9000` (или `224.50.0.50:9000`).
3. На ПК запустите наш Python-сервер [tools/mag_mcast_send.py](../tools/mag_mcast_send.py) (или утилиту Infomir `mcast`), передав `Bootstrap` на порт `9000` и `imageupdate` на порт `9001`:
   ```powershell
   python tools\mag_mcast_send.py --iface <IP-сетевой-карты-ПК> --bootstrap output\Bootstrap --image output\imageupdate
   ```
4. Дождитесь сообщений `Reception of an image is started` → `Writing` → автоматической перезагрузки.

### Способ Б — USB-флешка (`USB Bootstrap`)
1. Возьмите флешку 2–16 ГБ в формате **FAT32**.
2. Подготовьте структуру `mag254\Bootstrap` и `mag254\imageupdate`:
   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\mag_usb_prep.ps1 -DriveLetter E
   ```
3. Вставьте флешку в **задний USB-порт** MAG254.
4. В Bootloader Menu выберите **`Upgrade Tools` → `USB Bootstrap`**.

### Способ В — DHCP + TFTP
```powershell
python tools\mag_dhcp_tftp.py --tftp-root output --boot-file mag254/Bootstrap
```
В Bootloader Menu выберите **`Upgrade Tools` → `DHCP`**.

---

## Шаг 3. Обязательный полный бэкап NAND

Сразу после первой загрузки MAG254-DVRd снимите полный верифицированный дамп всех 10 разделов `/dev/mtd0..mtd9` и переменных U-Boot (`fw_printenv`).

1. Узнайте IP приставки (он отображается в нижней строке OSD на экране телевизора, либо выдаётся вашим роутером / `tools\mag_dhcp_tftp.py`).
2. Запустите скрипт бэкапа:
   ```powershell
   python tools\mag_backup.py --host <IP-приставки> --port 22 --user root --password mag254dvr
   ```
3. Скрипт использует встроенный `/usr/bin/nanddump` (с корректным обходом bad-блоков), выкачивает каждый раздел по SSH и дважды сверяет контрольные суммы **MD5** (на приставке и на ПК) + сохраняет `SHA256SUMS.txt`, `manifest.json` и `fw_printenv.txt` в папку `backups/mag254_<MAC>_<TIMESTAMP>/`.
4. Дождитесь сообщения **`FULL VERIFIED BACKUP COMPLETE`** и сохраните эту папку в надёжном месте.

---

## Шаг 4. Включение видеовыхода `1080p` (если стояло 576p/720p)

По умолчанию `mag-dvrd` автоматически считывает текущее разрешение HDMI из `/ram/stbvmode`. Чтобы приставка выводила чёткую картинку в `1920×1080`:
1. Либо в **Bootloader Menu → `TV System`** выберите **`1080p-50`** (и `Graphic Res → 720`), затем `Exit & Save`.
2. Либо по SSH выполните:
   ```sh
   fw_setenv tvsystem 1080p-50
   fw_setenv graphicres 720
   reboot
   ```

---

## Откат и аварийное восстановление

- **Мгновенный откат на исходную прошивку (10 секунд):**
  Bootloader Menu → `Boot Mode` → выберите ваш прежний банк (`NAND` / `NAND2`) → `Exit & Save`.
- **Полное восстановление заводской прошивки Infomir `0.2.18r24`:**
  Прошейте оригинальные `Bootstrap` и `imageupdate` (`0.2.18r24`) через `USB Bootstrap` или `MC Upgrade`.
