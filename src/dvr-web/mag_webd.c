/*
 * MAG254-DVRd Lightweight Embedded HTTP Server (Static SH4 musl)
 * Provides Russian/English Web UI, virtual IR remote, DVR config editor (/etc/dvr.conf),
 * live telemetry (/api/status), and NAND/env diagnostics (/api/diag).
 */

#define _GNU_SOURCE
#include "../dvr-viewer/config.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static volatile sig_atomic_t g_running = 1;
static char g_cfg_path[256] = "/etc/dvr.conf";
static char g_status_path[256] = "/ram/dvr_status.json";
static char g_cmd_fifo[256] = "/var/run/mag-dvrd.cmd";
static int  g_port = 8080;

static void on_sig(int s) { (void)s; g_running = 0; }

static void send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void send_response(int fd, int code, const char *status, const char *ctype,
                          const char *body, size_t body_len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        code, status, ctype, body_len);
    send_all(fd, hdr, (size_t)hlen);
    if (body && body_len > 0) send_all(fd, body, body_len);
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_sz; i++) {
        if (src[i] == '+') {
            dst[j++] = ' ';
        } else if (src[i] == '%' && src[i+1] && src[i+2]) {
            int h1 = hex_val(src[i+1]);
            int h2 = hex_val(src[i+2]);
            if (h1 >= 0 && h2 >= 0) {
                dst[j++] = (char)((h1 << 4) | h2);
                i += 2;
            } else {
                dst[j++] = src[i];
            }
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static int form_get(const char *body, const char *key, char *out, size_t out_sz) {
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            char raw[1024];
            size_t vlen = seg_len - klen - 1;
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, p + klen + 1, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, out_sz);
            return 1;
        }
        p = amp ? (amp + 1) : NULL;
    }
    return 0;
}

static void json_esc(const char *src, char *dst, size_t sz) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 2 < sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 3 >= sz) break;
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 32) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static void send_dvrd_cmd(const char *cmd) {
    int fd = open(g_cmd_fifo, O_WRONLY | O_NONBLOCK);
    if (fd < 0) return;
    char line[140];
    int n = snprintf(line, sizeof(line), "%s\n", cmd);
    ssize_t w = write(fd, line, (size_t)n);
    (void)w;
    close(fd);
}

static char *read_file_alloc(const char *path, size_t max_len, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = malloc(max_len + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, max_len, f);
    buf[n] = '\0';
    fclose(f);
    if (out_len) *out_len = n;
    return buf;
}

static void append_cmd_out(char *dst, size_t dst_sz, size_t *pos, const char *title, const char *cmd) {
    if (*pos + 64 >= dst_sz) return;
    *pos += (size_t)snprintf(dst + *pos, dst_sz - *pos, "=== %s ===\n", title);
    FILE *p = popen(cmd, "r");
    if (!p) return;
    while (*pos + 2 < dst_sz) {
        size_t r = fread(dst + *pos, 1, dst_sz - *pos - 2, p);
        if (r == 0) break;
        *pos += r;
    }
    dst[*pos] = '\0';
    pclose(p);
    if (*pos + 2 < dst_sz) {
        dst[(*pos)++] = '\n';
        dst[*pos] = '\0';
    }
}

static const char INDEX_HTML[] =
"<!DOCTYPE html><html lang='ru'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>MAG254-DVRd Управление</title><style>"
":root{--bg:#0d1117;--card:#161b22;--bd:#30363d;--tx:#e6edf3;--mu:#8b949e}"
"*{box-sizing:border-box}body{margin:0;font-family:system-ui,-apple-system,sans-serif;background:var(--bg);color:var(--tx);padding:16px}"
".wrap{max-width:1040px;margin:0 auto}.hdr{display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;margin-bottom:16px}"
"h1{margin:0;font-size:20px}.badge{background:#1f6feb;padding:4px 10px;border-radius:12px;font-size:12px}"
".card{background:var(--card);border:1px solid var(--bd);border-radius:10px;padding:14px;margin-bottom:16px}"
".card h2{margin:0 0 12px;font-size:15px;color:#58a6ff}"
".rc{display:flex;flex-wrap:wrap;gap:8px}"
"button{border:0;border-radius:8px;padding:10px 14px;font-weight:600;cursor:pointer;color:#fff;font-size:13px}"
".b-red{background:#e53935}.b-grn{background:#43a047}.b-yel{background:#d4a000;color:#111}.b-blu{background:#1e88e5}"
".b-dark{background:#30363d}.b-pri{background:#238636}.b-warn{background:#b62324}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:10px}"
".cam{background:#0d1117;border:1px solid var(--bd);border-radius:8px;padding:10px;font-size:13px}"
".dot{display:inline-block;width:9px;height:9px;border-radius:50%;margin-right:6px}"
".LIVE,.HW_LIVE,.HW_FULL{background:#2ecc71}.CONNECTING,.HW_FULLSCREEN{background:#f39c12}.NO_SIGNAL,.ERROR{background:#e74c3c}.PAUSED,.IDLE{background:#6e7681}"
".row{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:10px;margin-bottom:10px}"
"label{display:block;font-size:12px;color:var(--mu);margin-bottom:4px}"
"input,select{width:100%;padding:8px;border-radius:6px;border:1px solid var(--bd);background:#0d1117;color:var(--tx);font-size:13px}"
"pre{background:#0d1117;border:1px solid var(--bd);border-radius:8px;padding:10px;overflow:auto;max-height:320px;font-size:12px;white-space:pre-wrap}"
".msg{margin-left:10px;font-size:13px;color:#3fb950}"
"</style></head><body><div class='wrap'>"
"<div class='hdr'><h1>MAG254-DVRd — 4×RTSP DVR Клиент</h1><span id='topBadge' class='badge'>Загрузка...</span></div>"
"<div class='card'><h2>Виртуальный пульт ДУ (дублирует цветные кнопки пульта)</h2><div class='rc'>"
"<button class='b-red' onclick=\"cmd('cam 1')\">Красная: Камера 1</button>"
"<button class='b-grn' onclick=\"cmd('cam 2')\">Зелёная: Камера 2</button>"
"<button class='b-yel' onclick=\"cmd('cam 3')\">Жёлтая: Камера 3</button>"
"<button class='b-blu' onclick=\"cmd('cam 4')\">Синяя: Камера 4</button>"
"<button class='b-dark' onclick=\"cmd('quad')\">BACK/OK: Квадратор 2×2</button>"
"<button class='b-dark' onclick=\"cmd('osd')\">INFO: OSD вкл/выкл</button>"
"<button class='b-dark' onclick=\"cmd('reload')\">Переподключить</button>"
"</div></div>"
"<div class='card'><h2>Состояние 4 RTSP-потоков</h2><div id='camGrid' class='grid'></div></div>"
"<div class='card'><h2>Настройка DVR-сервера и камер (/etc/dvr.conf)</h2>"
"<div class='rc' style='margin-bottom:12px'>"
"<button type='button' class='b-dark' onclick=\"preset('hik')\">Шаблон Hikvision</button>"
"<button type='button' class='b-dark' onclick=\"preset('dahua')\">Шаблон Dahua / Imou</button>"
"<button type='button' class='b-dark' onclick=\"preset('xmdvrip')\">Шаблон XM DVRIP (34567)</button>"
"<button type='button' class='b-dark' onclick=\"preset('xm')\">Шаблон XM RTSP (554)</button>"
"<button type='button' class='b-dark' onclick=\"preset('generic')\">Шаблон MediaMTX / Generic</button>"
"</div>"
"<form id='cfgForm' onsubmit='return saveCfg(event)'>"
"<div class='row'>"
"<div><label>IP/хост DVR-сервера</label><input name='server_host' id='server_host'></div>"
"<div><label>RTSP порт</label><input name='rtsp_port' id='rtsp_port' type='number'></div>"
"<div><label>Логин DVR</label><input name='username' id='username'></div>"
"<div><label>Пароль DVR</label><input name='password' id='password' type='password'></div>"
"</div><div class='row'>"
"<div><label>Транспорт RTSP</label><select name='rtsp_transport' id='rtsp_transport'><option value='tcp'>TCP (рекомендуется)</option><option value='udp'>UDP</option></select></div>"
"<div><label>Режим 2×2 (CPU ST40 650MHz)</label><select name='quad_decode_mode' id='quad_decode_mode'><option value='hybrid'>2×HW + 2×SW (20+ fps, рекомендуется)</option><option value='all'>4×SW LUT (все кадры)</option><option value='keyframes'>Только I-кадры (мин. CPU)</option></select></div>"
"<div><label>Полноэкранный декодер</label><select name='fullscreen_backend' id='fullscreen_backend'><option value='hw'>Аппаратный STAPI H.264 (рекомендуется)</option><option value='sw'>Программный FFmpeg</option></select></div>"
"<div><label>Буфер HW-плеера (мс)</label><input name='hw_buffer_ms' id='hw_buffer_ms' type='number'></div>"
"</div>"
"<div id='camFields'></div>"
"<button class='b-pri' type='submit'>Сохранить и применить</button><span id='saveMsg' class='msg'></span>"
"</form></div>"
"<div class='card'><h2>Диагностика, MTD-разделы и управление</h2>"
"<div class='rc' style='margin-bottom:10px'>"
"<button class='b-dark' onclick='loadDiag()'>Обновить диагностику (/proc/mtd, fw_printenv, лог)</button>"
"<button class='b-warn' onclick=\"if(confirm('Перезагрузить MAG254?'))cmd('reboot')\">Перезагрузить приставку</button>"
"</div><pre id='diagOut'>Нажмите «Обновить диагностику»...</pre></div></div>"
"<script>"
"const COLORS=['Красная (Кам 1)','Зелёная (Кам 2)','Жёлтая (Кам 3)','Синяя (Кам 4)'];"
"function mkCamInputs(){let h='';for(let i=1;i<=4;i++){h+=`<div class='row' style='border-top:1px solid #30363d;padding-top:8px'>`"
"+`<div><label>${COLORS[i-1]} — Имя</label><input name='c${i}_name' id='c${i}_name'></div>`"
"+`<div><label>Субпоток 2×2 (sub_url)</label><input name='c${i}_sub' id='c${i}_sub'></div>`"
"+`<div><label>Основной поток Fullscreen (main_url)</label><input name='c${i}_main' id='c${i}_main'></div></div>`;}"
"document.getElementById('camFields').innerHTML=h;}"
"function authPart(){const u=encodeURIComponent(document.getElementById('username').value||'');const p=encodeURIComponent(document.getElementById('password').value||'');return u?`${u}:${p}@`:'';}"
"function preset(t){const h=document.getElementById('server_host').value||'192.168.1.100';const pt=document.getElementById('rtsp_port').value||'554';const a=authPart();"
"for(let i=1;i<=4;i++){let s='',m='';"
"if(t==='hik'){s=`rtsp://${a}${h}:${pt}/Streaming/Channels/${i}02`;m=`rtsp://${a}${h}:${pt}/Streaming/Channels/${i}01`;}"
"else if(t==='dahua'){s=`rtsp://${a}${h}:${pt}/cam/realmonitor?channel=${i}&subtype=1`;m=`rtsp://${a}${h}:${pt}/cam/realmonitor?channel=${i}&subtype=0`;}"
"else if(t==='xmdvrip'){const u=document.getElementById('username').value||'admin';const p=document.getElementById('password').value||'';"
"s=`dvrip://${u}:${p}@${h}:34567/ch=${i}&stream=Extra1`;m=`dvrip://${u}:${p}@${h}:34567/ch=${i}&stream=Main`;}"
"else if(t==='xm'){const u=document.getElementById('username').value||'admin';const p=document.getElementById('password').value||'';"
"s=`rtsp://${h}:${pt}/user=${u}&password=${p}&channel=${i}&stream=1.sdp`;m=`rtsp://${h}:${pt}/user=${u}&password=${p}&channel=${i}&stream=0.sdp`;}"
"else{s=`rtsp://${a}${h}:${pt}/cam${i}_sub`;m=`rtsp://${a}${h}:${pt}/cam${i}`;}"
"document.getElementById(`c${i}_sub`).value=s;document.getElementById(`c${i}_main`).value=m;}}"
"async function cmd(c){await fetch('/api/cmd',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'cmd='+encodeURIComponent(c)});setTimeout(poll,300);}"
"async function loadCfg(){const r=await fetch('/api/config');const c=await r.json();"
"['server_host','rtsp_port','username','password','rtsp_transport','quad_decode_mode','fullscreen_backend','hw_buffer_ms'].forEach(k=>{if(document.getElementById(k))document.getElementById(k).value=(c[k]!==undefined&&c[k]!==null)?c[k]:'';});"
"for(let i=1;i<=4;i++){const cm=c.cameras[i-1];document.getElementById(`c${i}_name`).value=cm.name;document.getElementById(`c${i}_sub`).value=cm.sub_url;document.getElementById(`c${i}_main`).value=cm.main_url;}}"
"async function saveCfg(e){e.preventDefault();const fd=new URLSearchParams(new FormData(e.target));"
"const r=await fetch('/api/config',{method:'POST',body:fd});const el=document.getElementById('saveMsg');"
"el.textContent=r.ok?'Сохранено и применено!':'Ошибка сохранения';setTimeout(()=>el.textContent='',3500);poll();return false;}"
"async function poll(){try{const r=await fetch('/api/status');if(!r.ok)return;const s=await r.json();"
"document.getElementById('topBadge').textContent=`${s.mode==='quad'?'Режим 2×2':'Камера '+s.active_cam} | ${s.ip} | ${s.fb_width}×${s.fb_height} | up ${s.uptime_sec}s`;"
"document.getElementById('camGrid').innerHTML=s.cameras.map(c=>`<div class='cam'><div><span class='dot ${c.status}'></span><b>[${c.color}] ${c.name}</b></div>`"
"+`<div style='color:#8b949e;margin-top:4px'>Статус: ${c.status} | ${c.width}×${c.height} @ ${c.fps} fps (${c.codec||'-'})</div>`"
"+`<div style='color:#8b949e'>Кадров: ${c.frames} | Переподкл.: ${c.reconnects}</div>`"
"+(c.error?`<div style='color:#f85149'>${c.error}</div>`:'')+`</div>`).join('');}catch(e){}}"
"async function loadDiag(){const r=await fetch('/api/diag');document.getElementById('diagOut').textContent=await r.text();}"
"mkCamInputs();loadCfg();poll();setInterval(poll,2000);"
"</script></body></html>";

static void handle_client(int cfd) {
    struct timeval tv = { 5, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[16384];
    ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
    if (n <= 0) return;
    req[n] = '\0';

    /* Read remaining body if Content-Length exceeds first packet */
    char *hdr_end = strstr(req, "\r\n\r\n");
    if (hdr_end) {
        char *cl = strcasestr(req, "Content-Length:");
        if (cl && cl < hdr_end) {
            size_t expect = (size_t)atoi(cl + 15);
            size_t body_off = (size_t)(hdr_end + 4 - req);
            while ((size_t)n < body_off + expect && (size_t)n < sizeof(req) - 1) {
                ssize_t m = recv(cfd, req + n, sizeof(req) - 1 - (size_t)n, 0);
                if (m <= 0) break;
                n += m;
                req[n] = '\0';
            }
        }
    }

    char method[16] = "", path[256] = "";
    if (sscanf(req, "%15s %255s", method, path) != 2) {
        send_response(cfd, 400, "Bad Request", "text/plain", "Bad Request", 11);
        return;
    }
    char *body = hdr_end ? (hdr_end + 4) : "";

    if (strcmp(method, "GET") == 0 && (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
        send_response(cfd, 200, "OK", "text/html; charset=utf-8", INDEX_HTML, sizeof(INDEX_HTML) - 1);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/status") == 0) {
        size_t slen = 0;
        char *st = read_file_alloc(g_status_path, 32768, &slen);
        if (st) {
            send_response(cfd, 200, "OK", "application/json", st, slen);
            free(st);
        } else {
            const char *fb = "{\"mode\":\"starting\",\"active_cam\":0,\"ip\":\"-\",\"fb_width\":0,\"fb_height\":0,\"uptime_sec\":0,\"cameras\":[]}";
            send_response(cfd, 200, "OK", "application/json", fb, strlen(fb));
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/config") == 0) {
        DvrConfig cfg;
        dvr_config_load(g_cfg_path, &cfg);
        char out[8192];
        char eh[256], eu[128], ep[128];
        json_esc(cfg.server_host, eh, sizeof(eh));
        json_esc(cfg.username, eu, sizeof(eu));
        json_esc(cfg.password, ep, sizeof(ep));
        int pos = snprintf(out, sizeof(out),
            "{\"server_host\":\"%s\",\"rtsp_port\":%d,\"username\":\"%s\",\"password\":\"%s\","
            "\"rtsp_transport\":\"%s\",\"quad_decode_mode\":\"%s\",\"fullscreen_backend\":\"%s\","
            "\"hw_buffer_ms\":%d,\"osd_enabled\":%d,\"cameras\":[",
            eh, cfg.rtsp_port, eu, ep,
            cfg.rtsp_transport, cfg.quad_decode_mode, cfg.fullscreen_backend,
            cfg.hw_buffer_ms, cfg.osd_enabled);
        for (int i = 0; i < DVR_MAX_CAMS; i++) {
            char cn[128], cs[1024], cm[1024];
            json_esc(cfg.cams[i].name, cn, sizeof(cn));
            json_esc(cfg.cams[i].sub_url, cs, sizeof(cs));
            json_esc(cfg.cams[i].main_url, cm, sizeof(cm));
            pos += snprintf(out + pos, sizeof(out) - (size_t)pos,
                "{\"name\":\"%s\",\"sub_url\":\"%s\",\"main_url\":\"%s\"}%s",
                cn, cs, cm, (i < DVR_MAX_CAMS - 1) ? "," : "");
        }
        pos += snprintf(out + pos, sizeof(out) - (size_t)pos, "]}");
        send_response(cfd, 200, "OK", "application/json", out, (size_t)pos);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/config") == 0) {
        DvrConfig cfg;
        dvr_config_load(g_cfg_path, &cfg);
        char val[DVR_STR_MAX];
        if (form_get(body, "server_host", val, sizeof(val))) snprintf(cfg.server_host, sizeof(cfg.server_host), "%s", val);
        if (form_get(body, "rtsp_port", val, sizeof(val))) cfg.rtsp_port = atoi(val);
        if (form_get(body, "username", val, sizeof(val))) snprintf(cfg.username, sizeof(cfg.username), "%s", val);
        if (form_get(body, "password", val, sizeof(val))) snprintf(cfg.password, sizeof(cfg.password), "%s", val);
        if (form_get(body, "rtsp_transport", val, sizeof(val))) snprintf(cfg.rtsp_transport, sizeof(cfg.rtsp_transport), "%s", val);
        if (form_get(body, "quad_decode_mode", val, sizeof(val))) snprintf(cfg.quad_decode_mode, sizeof(cfg.quad_decode_mode), "%s", val);
        if (form_get(body, "fullscreen_backend", val, sizeof(val))) snprintf(cfg.fullscreen_backend, sizeof(cfg.fullscreen_backend), "%s", val);
        if (form_get(body, "hw_buffer_ms", val, sizeof(val))) cfg.hw_buffer_ms = atoi(val);
        for (int i = 0; i < DVR_MAX_CAMS; i++) {
            char k[32];
            snprintf(k, sizeof(k), "c%d_name", i + 1);
            if (form_get(body, k, val, sizeof(val))) snprintf(cfg.cams[i].name, sizeof(cfg.cams[i].name), "%s", val);
            snprintf(k, sizeof(k), "c%d_sub", i + 1);
            if (form_get(body, k, val, sizeof(val))) snprintf(cfg.cams[i].sub_url, sizeof(cfg.cams[i].sub_url), "%s", val);
            snprintf(k, sizeof(k), "c%d_main", i + 1);
            if (form_get(body, k, val, sizeof(val))) snprintf(cfg.cams[i].main_url, sizeof(cfg.cams[i].main_url), "%s", val);
        }
        if (dvr_config_save(g_cfg_path, &cfg) == 0) {
            /* Mirror backup config to /mnt/Userfs if writable */
            if (access("/mnt/Userfs", W_OK) == 0) {
                dvr_config_save("/mnt/Userfs/dvr.conf", &cfg);
            }
            send_dvrd_cmd("reload");
            send_response(cfd, 200, "OK", "application/json", "{\"ok\":true}", 11);
        } else {
            send_response(cfd, 500, "Error", "application/json", "{\"ok\":false}", 12);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/cmd") == 0) {
        char cmd[128] = "";
        if (form_get(body, "cmd", cmd, sizeof(cmd)) && cmd[0]) {
            if (strcmp(cmd, "reboot") == 0) {
                send_response(cfd, 200, "OK", "application/json", "{\"ok\":true,\"rebooting\":true}", 28);
                close(cfd);
                sync();
                if (fork() == 0) { sleep(1); execl("/sbin/reboot", "reboot", (char *)NULL); _exit(0); }
                return;
            }
            send_dvrd_cmd(cmd);
            send_response(cfd, 200, "OK", "application/json", "{\"ok\":true}", 11);
        } else {
            send_response(cfd, 400, "Bad Request", "application/json", "{\"ok\":false}", 12);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/diag") == 0) {
        char *diag = calloc(1, 32768);
        if (diag) {
            size_t pos = 0;
            append_cmd_out(diag, 32768, &pos, "UNAME & CMDLINE", "uname -a; cat /proc/cmdline 2>/dev/null");
            append_cmd_out(diag, 32768, &pos, "/proc/mtd", "cat /proc/mtd 2>/dev/null");
            append_cmd_out(diag, 32768, &pos, "fw_printenv", "fw_printenv 2>/dev/null || true");
            append_cmd_out(diag, 32768, &pos, "MEMORY & STORAGE", "free 2>/dev/null; df -h 2>/dev/null");
            append_cmd_out(diag, 32768, &pos, "LAST 60 LOG LINES", "tail -n 60 /ram/mag-dvrd.log 2>/dev/null || true");
            send_response(cfd, 200, "OK", "text/plain; charset=utf-8", diag, pos);
            free(diag);
        }
    } else {
        send_response(cfd, 404, "Not Found", "text/plain", "Not Found", 9);
    }
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) snprintf(g_cfg_path, sizeof(g_cfg_path), "%s", argv[++i]);
        else if (strcmp(argv[i], "--status") == 0 && i + 1 < argc) snprintf(g_status_path, sizeof(g_status_path), "%s", argv[++i]);
        else if (strcmp(argv[i], "--cmd-fifo") == 0 && i + 1 < argc) snprintf(g_cmd_fifo, sizeof(g_cmd_fifo), "%s", argv[++i]);
        else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) g_port = atoi(argv[++i]);
    }

    DvrConfig cfg;
    if (dvr_config_load(g_cfg_path, &cfg) == 0 && argc == 1) {
        g_port = cfg.web_port;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) return 1;
    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)g_port);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(sfd, 16) != 0) {
        fprintf(stderr, "mag-webd: cannot bind port %d: %s\n", g_port, strerror(errno));
        close(sfd);
        return 1;
    }

    fprintf(stderr, "mag-webd listening on 0.0.0.0:%d (config=%s)\n", g_port, g_cfg_path);

    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sfd, &rfds);
        struct timeval tv = { 1, 0 };
        if (select(sfd + 1, &rfds, NULL, NULL, &tv) > 0 && FD_ISSET(sfd, &rfds)) {
            int cfd = accept(sfd, NULL, NULL);
            if (cfd >= 0) {
                handle_client(cfd);
                close(cfd);
            }
        }
    }

    close(sfd);
    return 0;
}
