/*
 * mag-hwplay: Minimal native glibc-2.10.2 dual-STVID hardware decoder daemon for MAG254-DVRd v2.0.
 * Links directly against /home/default/libstbplayer.so to provide:
 *   - Simultaneous STVID[0] + STVID[1] hardware H.264 decoding
 *   - Sub-millisecond viewport resizing (STB_SetViewport)
 *   - Low-latency startup (STB_ShowVideoImmediately(1), STB_SetPCRModeEnabled(0), small input buffer)
 *   - Real-time unbuffered event reporting over stdout pipe
 *   - Clean STB_ReleasePlayer() on quit/SIGTERM so STAPI is never left dirty
 */

#define _GNU_SOURCE
#include <stdbool.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "stbplayer.h"

struct mag_timespec { long tv_sec; long tv_nsec; };
struct mag_timeval  { long tv_sec; long tv_usec; };
extern int clock_gettime(int clk_id, struct mag_timespec *tp);
extern int mag_select(int nfds, fd_set *r, fd_set *w, fd_set *e, struct mag_timeval *tv) __asm__("select");
extern int mag_sscanf(const char *s, const char *fmt, ...) __asm__("sscanf");
#define sscanf mag_sscanf

static volatile sig_atomic_t g_quit = 0;
static int g_evt_fd = -1;
static unsigned long long g_play_t0_ms[2] = { 0, 0 };

static void on_sig(int sig) {
    (void)sig;
    g_quit = 1;
}

static unsigned long long now_ms(void) {
    struct mag_timespec ts;
    clock_gettime(1 /* CLOCK_MONOTONIC */, &ts);
    return (unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)(ts.tv_nsec / 1000000L);
}

static void emit_line(const char *line) {
    if (g_evt_fd >= 0) {
        size_t len = strlen(line);
        ssize_t w = write(g_evt_fd, line, len);
        (void)w;
    }
}

static int on_evt(unsigned int evt, const char *params, int player_id, int playback_id) {
    (void)params;
    (void)playback_id;
    int pid = (player_id >= 0 && player_id < 2) ? player_id : 0;
    unsigned long long dt = g_play_t0_ms[pid] ? (now_ms() - g_play_t0_ms[pid]) : 0;
    char buf[96];
    snprintf(buf, sizeof(buf), "EVT %d 0x%x %llu\n", pid, evt, dt);
    emit_line(buf);
    return 0;
}

int main(int argc, char **argv) {
    /* Duplicate stdout for clean structured protocol BEFORE libstbplayer spams stdout */
    g_evt_fd = dup(STDOUT_FILENO);
    if (argc > 1 && strcmp(argv[1], "--quiet") == 0) {
        /* Redirect library chatter to stderr */
        dup2(STDERR_FILENO, STDOUT_FILENO);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    HPlayer h = STB_CreatePlayer();
    if (!h) {
        emit_line("ERR create_failed\n");
        return 1;
    }

    STB_SetEventCallbackMulti(h, on_evt);
    int cnt = STB_GetPlayerCnt(h);
    if (cnt < 1) cnt = 1;
    if (cnt > 2) cnt = 2;

    STB_SetTopWin(h, 0);
    STB_SetAlphaLevel(h, 255);
    for (int i = 0; i < cnt; i++) {
        STB_SetActivePlayer(h, i);
        STB_SetAspect(h, 0x00); /* Stretch to fill viewport / fullscreen */
        STB_SetPCRModeEnabled(h, 0);
        STB_ShowVideoImmediately(h, 1);
        STB_SetInputBufferSize(h, 50, 0);
    }

    char ready[64];
    snprintf(ready, sizeof(ready), "READY %d\n", cnt);
    emit_line(ready);

    char line[1024];
    size_t used = 0;
    while (!g_quit) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        struct mag_timeval tv = { 0, 200000 };
        int r = mag_select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);
        if (r < 0) continue;
        if (r == 0) continue;
        if (!FD_ISSET(STDIN_FILENO, &rfds)) continue;

        ssize_t n = read(STDIN_FILENO, line + used, sizeof(line) - 1 - used);
        if (n <= 0) break; /* EOF or error */
        used += (size_t)n;
        line[used] = '\0';

        char *nl;
        while ((nl = strchr(line, '\n')) != NULL) {
            *nl = '\0';
            size_t l = strlen(line);
            while (l > 0 && line[l - 1] == '\r') line[--l] = '\0';

            if (l > 0) {
                char cmd[32] = "";
                sscanf(line, "%31s", cmd);

                if (strcmp(cmd, "quit") == 0) {
                    g_quit = 1;
                    break;
                } else if (strcmp(cmd, "vp") == 0) {
                    int pid = 0, x = 0, y = 0, w = 0, ht = 0;
                    if (sscanf(line, "vp %d %d %d %d %d", &pid, &x, &y, &w, &ht) == 5 &&
                        pid >= 0 && pid < cnt) {
                        STB_SetActivePlayer(h, pid);
                        STB_SetAspect(h, 0x00);
                        Viewport_Info vp = { x, y, w, ht };
                        STB_SetViewport(h, &vp);
                    }
                } else if (strcmp(cmd, "fs") == 0) {
                    int pid = 0;
                    if (sscanf(line, "fs %d", &pid) == 1 && pid >= 0 && pid < cnt) {
                        STB_SetActivePlayer(h, pid);
                        STB_SetAspect(h, 0x00);
                        PIG_Info pig = { 1, 0, 0, 0 };
                        STB_SetPIG(h, &pig);
                    }
                } else if (strcmp(cmd, "play") == 0) {
                    int pid = 0, bsize = 50, pcr = 0, imm = 1;
                    char sol[32] = "", url[700] = "";
                    int np = sscanf(line, "play %d %31s %699s %d %d %d",
                                    &pid, sol, url, &bsize, &pcr, &imm);
                    if (np >= 3 && pid >= 0 && pid < cnt) {
                        g_play_t0_ms[pid] = now_ms();
                        STB_SetActivePlayer(h, pid);
                        STB_Stop(h);
                        STB_SetAspect(h, 0x00);
                        STB_SetInputBufferSize(h, bsize, 0);
                        STB_SetPCRModeEnabled(h, pcr);
                        STB_ShowVideoImmediately(h, imm);
                        STBStatus_e rc = STB_PlaySolution(h, sol, url);
                        char resp[64];
                        snprintf(resp, sizeof(resp), "PLAYRC %d %u\n", pid, rc);
                        emit_line(resp);
                    }
                } else if (strcmp(cmd, "stop") == 0) {
                    int pid = 0;
                    if (sscanf(line, "stop %d", &pid) == 1 && pid >= 0 && pid < cnt) {
                        STB_SetActivePlayer(h, pid);
                        STB_Stop(h);
                    }
                } else if (strcmp(cmd, "swap") == 0 && cnt >= 2) {
                    STB_SwapPlayers(h, 0, 1);
                } else if (strcmp(cmd, "topg") == 0) {
                    STB_SetTopWin(h, 0);
                } else if (strcmp(cmd, "topv") == 0) {
                    STB_SetTopWin(h, 1);
                } else if (strcmp(cmd, "alg") == 0) {
                    int a = 255;
                    if (sscanf(line, "alg %d", &a) == 1) {
                        STB_SetAlphaLevel(h, (u8)a);
                    }
                } else if (strcmp(cmd, "info") == 0) {
                    int pid = 0;
                    if (sscanf(line, "info %d", &pid) == 1 && pid >= 0 && pid < cnt) {
                        STB_SetActivePlayer(h, pid);
                        STB_VideoInfo vi;
                        memset(&vi, 0, sizeof(vi));
                        STB_GetVideoInfo(h, &vi);
                        STB_PlayerStat st;
                        memset(&st, 0, sizeof(st));
                        STB_GetRawStatistics(h, &st);
                        char resp[128];
                        snprintf(resp, sizeof(resp), "INFO %d %u %u %u %u %u %u\n",
                                 pid, vi.uiImageWidth, vi.uiImageHeight, vi.eFrameRate,
                                 st.m_continuityErrors, st.m_rtpErrors, st.m_decodingErrors);
                        emit_line(resp);
                    }
                }
            }

            size_t rem = used - (size_t)(nl - line + 1);
            memmove(line, nl + 1, rem);
            used = rem;
            line[used] = '\0';
        }
        if (used >= sizeof(line) - 2) used = 0;
    }

    for (int i = 0; i < cnt; i++) {
        STB_SetActivePlayer(h, i);
        STB_Stop(h);
    }
    STB_ReleasePlayer(h);
    emit_line("BYE\n");
    if (g_evt_fd >= 0) close(g_evt_fd);
    return 0;
}
