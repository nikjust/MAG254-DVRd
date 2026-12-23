#ifndef MAG_DVR_CONFIG_H
#define MAG_DVR_CONFIG_H

#define DVR_MAX_CAMS 4
#define DVR_STR_MAX  512
#define DVR_NAME_MAX 64

typedef struct {
    char name[DVR_NAME_MAX];
    char sub_url[DVR_STR_MAX];
    char main_url[DVR_STR_MAX];
} DvrCameraConfig;

typedef struct {
    char server_name[DVR_NAME_MAX];
    char server_host[128];
    int  rtsp_port;
    char username[64];
    char password[64];
    char rtsp_transport[16];      /* "tcp" or "udp" */
    char quad_decode_mode[32];    /* "keyframes" or "all" */
    char fullscreen_backend[16];  /* "hw" or "sw" */
    char hw_solution[32];         /* "ffmpeg" or "auto" */
    int  hw_buffer_ms;
    int  osd_enabled;
    int  reconnect_sec;
    int  web_port;
    char fb_device[64];
    char lirc_socket[64];
    char player_bin[128];
    DvrCameraConfig cams[DVR_MAX_CAMS];
} DvrConfig;

void dvr_config_defaults(DvrConfig *cfg);
int  dvr_config_load(const char *path, DvrConfig *cfg);
int  dvr_config_save(const char *path, const DvrConfig *cfg);

#endif
