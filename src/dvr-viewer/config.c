#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    snprintf(dst, dst_sz, "%s", src);
}

void dvr_config_defaults(DvrConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    copy_str(cfg->server_name, sizeof(cfg->server_name), "DVR Server");
    copy_str(cfg->server_host, sizeof(cfg->server_host), "192.168.1.100");
    cfg->rtsp_port = 554;
    copy_str(cfg->username, sizeof(cfg->username), "admin");
    copy_str(cfg->password, sizeof(cfg->password), "");
    copy_str(cfg->rtsp_transport, sizeof(cfg->rtsp_transport), "tcp");
    copy_str(cfg->quad_decode_mode, sizeof(cfg->quad_decode_mode), "hybrid");
    copy_str(cfg->fullscreen_backend, sizeof(cfg->fullscreen_backend), "hw");
    copy_str(cfg->hw_solution, sizeof(cfg->hw_solution), "ffrt");
    cfg->hw_buffer_ms = 50;
    cfg->osd_enabled = 1;
    cfg->reconnect_sec = 3;
    cfg->web_port = 8080;
    copy_str(cfg->fb_device, sizeof(cfg->fb_device), "/dev/fb0");
    copy_str(cfg->lirc_socket, sizeof(cfg->lirc_socket), "/dev/lircd");
    copy_str(cfg->player_bin, sizeof(cfg->player_bin), "/usr/local/bin/mag-hwplay");

    const char *def_names[DVR_MAX_CAMS] = {
        "CAM 1 [RED]", "CAM 2 [GREEN]", "CAM 3 [YELLOW]", "CAM 4 [BLUE]"
    };
    for (int i = 0; i < DVR_MAX_CAMS; i++) {
        copy_str(cfg->cams[i].name, sizeof(cfg->cams[i].name), def_names[i]);
        snprintf(cfg->cams[i].sub_url, sizeof(cfg->cams[i].sub_url),
                 "rtsp://admin:@192.168.1.100:554/cam/realmonitor?channel=%d&subtype=1", i + 1);
        snprintf(cfg->cams[i].main_url, sizeof(cfg->cams[i].main_url),
                 "rtsp://admin:@192.168.1.100:554/cam/realmonitor?channel=%d&subtype=0", i + 1);
    }
}

int dvr_config_load(const char *path, DvrConfig *cfg) {
    dvr_config_defaults(cfg);
    FILE *f = fopen(path, "r");
    if (!f) return -1;

    char line[1024];
    char section[64] = "";

    while (fgets(line, sizeof(line), f)) {
        char *p = trim(line);
        if (!*p || *p == '#' || *p == ';') continue;

        if (*p == '[') {
            char *end = strchr(p, ']');
            if (end) {
                *end = '\0';
                copy_str(section, sizeof(section), trim(p + 1));
            }
            continue;
        }

        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim(p);
        char *val = trim(eq + 1);

        if (strcmp(section, "dvr") == 0) {
            if (strcmp(key, "server_name") == 0) copy_str(cfg->server_name, sizeof(cfg->server_name), val);
            else if (strcmp(key, "server_host") == 0) copy_str(cfg->server_host, sizeof(cfg->server_host), val);
            else if (strcmp(key, "rtsp_port") == 0) cfg->rtsp_port = atoi(val);
            else if (strcmp(key, "username") == 0) copy_str(cfg->username, sizeof(cfg->username), val);
            else if (strcmp(key, "password") == 0) copy_str(cfg->password, sizeof(cfg->password), val);
            else if (strcmp(key, "rtsp_transport") == 0) copy_str(cfg->rtsp_transport, sizeof(cfg->rtsp_transport), val);
            else if (strcmp(key, "quad_decode_mode") == 0) copy_str(cfg->quad_decode_mode, sizeof(cfg->quad_decode_mode), val);
            else if (strcmp(key, "fullscreen_backend") == 0) copy_str(cfg->fullscreen_backend, sizeof(cfg->fullscreen_backend), val);
            else if (strcmp(key, "hw_solution") == 0) copy_str(cfg->hw_solution, sizeof(cfg->hw_solution), val);
            else if (strcmp(key, "hw_buffer_ms") == 0) cfg->hw_buffer_ms = atoi(val);
            else if (strcmp(key, "osd_enabled") == 0) cfg->osd_enabled = atoi(val) ? 1 : 0;
            else if (strcmp(key, "reconnect_sec") == 0) cfg->reconnect_sec = atoi(val);
            else if (strcmp(key, "web_port") == 0) cfg->web_port = atoi(val);
            else if (strcmp(key, "fb_device") == 0) copy_str(cfg->fb_device, sizeof(cfg->fb_device), val);
            else if (strcmp(key, "lirc_socket") == 0) copy_str(cfg->lirc_socket, sizeof(cfg->lirc_socket), val);
            else if (strcmp(key, "player_bin") == 0) copy_str(cfg->player_bin, sizeof(cfg->player_bin), val);
        } else if (strncmp(section, "camera", 6) == 0) {
            int idx = atoi(section + 6) - 1;
            if (idx >= 0 && idx < DVR_MAX_CAMS) {
                if (strcmp(key, "name") == 0) copy_str(cfg->cams[idx].name, sizeof(cfg->cams[idx].name), val);
                else if (strcmp(key, "sub_url") == 0) copy_str(cfg->cams[idx].sub_url, sizeof(cfg->cams[idx].sub_url), val);
                else if (strcmp(key, "main_url") == 0) copy_str(cfg->cams[idx].main_url, sizeof(cfg->cams[idx].main_url), val);
            }
        }
    }

    fclose(f);
    if (cfg->hw_buffer_ms < 20) cfg->hw_buffer_ms = 20;
    if (cfg->hw_buffer_ms > 5000) cfg->hw_buffer_ms = 5000;
    if (cfg->reconnect_sec < 1) cfg->reconnect_sec = 1;
    if (cfg->reconnect_sec > 60) cfg->reconnect_sec = 60;
    if (cfg->web_port < 1 || cfg->web_port > 65535) cfg->web_port = 8080;
    return 0;
}

int dvr_config_save(const char *path, const DvrConfig *cfg) {
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;

    fprintf(f, "# MAG254-DVRd configuration\n\n");
    fprintf(f, "[dvr]\n");
    fprintf(f, "server_name=%s\n", cfg->server_name);
    fprintf(f, "server_host=%s\n", cfg->server_host);
    fprintf(f, "rtsp_port=%d\n", cfg->rtsp_port);
    fprintf(f, "username=%s\n", cfg->username);
    fprintf(f, "password=%s\n", cfg->password);
    fprintf(f, "rtsp_transport=%s\n", cfg->rtsp_transport);
    fprintf(f, "quad_decode_mode=%s\n", cfg->quad_decode_mode);
    fprintf(f, "fullscreen_backend=%s\n", cfg->fullscreen_backend);
    fprintf(f, "hw_solution=%s\n", cfg->hw_solution);
    fprintf(f, "hw_buffer_ms=%d\n", cfg->hw_buffer_ms);
    fprintf(f, "osd_enabled=%d\n", cfg->osd_enabled ? 1 : 0);
    fprintf(f, "reconnect_sec=%d\n", cfg->reconnect_sec);
    fprintf(f, "web_port=%d\n", cfg->web_port);
    fprintf(f, "fb_device=%s\n", cfg->fb_device);
    fprintf(f, "lirc_socket=%s\n", cfg->lirc_socket);
    fprintf(f, "player_bin=%s\n", cfg->player_bin);

    for (int i = 0; i < DVR_MAX_CAMS; i++) {
        fprintf(f, "\n[camera%d]\n", i + 1);
        fprintf(f, "name=%s\n", cfg->cams[i].name);
        fprintf(f, "sub_url=%s\n", cfg->cams[i].sub_url);
        fprintf(f, "main_url=%s\n", cfg->cams[i].main_url);
    }

    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}
