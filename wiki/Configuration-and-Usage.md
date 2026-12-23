# Настройка и эксплуатация

Управлять **MAG254-DVRd** можно четырьмя способами: с **ИК-пульта ДУ**, через **веб-интерфейс (`:8080`)**, утилитой **`dvr-ctl` по SSH** и напрямую через командный FIFO `/ram/run/mag-dvrd.cmd`.

---

## 1. Веб-интерфейс (`http://<IP-приставки>:8080/`)

Веб-сервер `mag-webd` запускается автоматически вместе с прошивкой и предоставляет:
- **Виртуальный пульт ДУ:** кнопки `2×2`, `CAM 1..4`, `OSD`, `Перезагрузить потоки`.
- **Live-мониторинг:** текущий режим, аптайм, статус каждой камеры (`HW_LIVE`, `LIVE`, `HW_FULL`, `CONNECTING`, `ERROR`), кодек, разрешение и реальный FPS.
- **Быстрые шаблоны URL:**
  - `Шаблон XM DVRIP (34567)` — рекомендуется для XM/Xiongmai/XMEye регистраторов.
  - `Шаблон Hikvision`, `Шаблон Dahua/Imou`, `Шаблон XM RTSP`, `MediaMTX`.
- **Сохранение настроек:** запись в `/etc/dvr.conf` + автоматическая резервная копия в `/mnt/Userfs/dvr.conf` (сохраняется при перепрошивке).

---

## 2. Справочник конфигурации `/etc/dvr.conf`

```ini
[dvr]
server_name=DVR Server
server_host=192.168.1.100
rtsp_port=554
username=admin
password=
rtsp_transport=tcp
quad_decode_mode=hybrid
fullscreen_backend=hw
hw_solution=ffrt
hw_buffer_ms=50
osd_enabled=1
reconnect_sec=3
web_port=8080
fb_device=/dev/fb0
lirc_socket=/dev/lircd
player_bin=/usr/local/bin/mag-hwplay

[camera1]
name=CAM 1 [RED]
sub_url=dvrip://admin:PASS@192.168.1.100:34567/ch=1&stream=Extra1
main_url=dvrip://admin:PASS@192.168.1.100:34567/ch=1&stream=Main
```

### Основные параметры секции `[dvr]`

| Параметр | Значения | Описание |
|---|---|---|
| `quad_decode_mode` | `hybrid` (рек.), `keyframes`, `all` | Режим декодирования сетки 2×2. `hybrid` задействует 2×HW (`STVID[0..1]`) + 2×SW (BT.601 LUT). |
| `fullscreen_backend` | `hw` (рек.), `sw` | Декодер полноэкранного режима. `hw` использует аппаратный `STVID[0]` (`MAIN_VID`). |
| `hw_solution` | `ffrt` (рек.) | Движок `libstbplayer.so` для локального MPEG-TS UDP-потока. |
| `hw_buffer_ms` | `50`..`500` | Базовый буфер (в v2.1.2+ автоматически ограничивается снизу `>= 200 мс` для SD и `>= 250 мс` для HD с `PCR=1`). |
| `rtsp_transport` | `tcp`, `udp` | Транспорт для `rtsp://`-ссылок (`dvrip://` всегда использует TCP). |
| `osd_enabled` | `1` / `0` | Отображение подписей камер и нижней строки со статусом и IP. |
| `reconnect_sec` | `3` | Пауза перед переподключением при обрыве камеры (в секундах). |
| `player_bin` | `/usr/local/bin/mag-hwplay` | Путь к помощнику аппаратных декодеров STVID. |

---

## 3. Управление по SSH и `dvr-ctl`

Доступ по SSH открыт на порту `22`:
- **Логин:** `root`
- **Пароль по умолчанию:** `mag254dvr` (рекомендуется сменить командой `passwd` после настройки).

### Команды `dvr-ctl` и FIFO `/ram/run/mag-dvrd.cmd`
```sh
dvr-ctl quad          # Переключить в сетку 2×2
dvr-ctl cam 1         # Полноэкранный режим камеры 1..4
dvr-ctl toggle 2      # Переключить камеру 2 <-> 2×2
dvr-ctl next          # Следующая камера
dvr-ctl prev          # Предыдущая камера
dvr-ctl osd           # Вкл/выкл OSD
dvr-ctl reload        # Перечитать /etc/dvr.conf без перезапуска процесса
```
Те же команды можно отправлять напрямую в FIFO:
```sh
echo "cam 3" > /ram/run/mag-dvrd.cmd
```

### JSON-статус (`/ram/dvr_status.json`)
Демон `mag-dvrd` каждую секунду обновляет файл `/ram/dvr_status.json` (доступен также по HTTP `GET http://<IP>:8080/api/status`), содержащий текущий режим, число аппаратных декодеров, аптайм, FPS, разрешение и счётчик переподключений по каждой камере.

### Безопасный перезапуск `mag-dvrd`
> **Важно:** никогда не убивайте `mag-dvrd` или `mag-hwplay` через `kill -9` (`SIGKILL`), иначе `libstbplayer.so` не успеет вызвать `STB_ReleasePlayer()`. Используйте только мягкий `SIGTERM`:
```sh
killall -TERM mag-dvrd
```
Супервизор `/usr/local/bin/dvr-launch.sh` дождётся корректного освобождения `STVID` и автоматически перезапустит демон через 2 секунды.
