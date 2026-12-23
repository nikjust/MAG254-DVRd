/*
 * Native XM / Xiongmai DVRIP (Sofia TCP port 34567) H.264 stream client for MAG254-DVRd v2.1.
 * URL format:
 *   dvrip://user:pass@host:34567/ch=1&stream=Extra1
 *   dvrip://user:pass@host:34567/ch=1&stream=Main
 *
 * Advantages over RTSP on XM DVRs:
 *   - ~30 ms login + ~150 ms to first complete H.264 Annex-B I-frame (SPS+PPS+IDR included!)
 *   - Zero libavformat probing delay, zero RTP packetization overhead, zero packet loss
 *   - Clean 16B/8B frame headers (00 00 01 FC = I-frame, 00 00 01 FD = P-frame)
 */

#ifndef MAG_DVRIP_H
#define MAG_DVRIP_H

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <libavutil/md5.h>

typedef struct {
    char host[128];
    int  port;
    char user[64];
    char pass[64];
    int  channel;       /* 0-based for DVRIP (ch=1 in URL -> 0) */
    char stream[16];    /* "Main" or "Extra1" */
} DvripUrl;

typedef struct {
    int ctrl_fd;
    int media_fd;
    uint32_t sid;
    uint32_t seq;
    int64_t last_ka_ms;
    DvripUrl u;

    /* Reassembly buffer for fragmented 1412 packets */
    uint8_t *buf;
    size_t   len;
    size_t   cap;

    int width;
    int height;
    int fps;
} DvripClient;

static inline int64_t dvrip_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static inline void dvrip_sofia_hash(const char *password, char out[9]) {
    static const char CHARS[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    uint8_t md5[16];
    av_md5_sum(md5, (const uint8_t *)password, (int)strlen(password));
    for (int i = 0; i < 8; i++) {
        out[i] = CHARS[((unsigned int)md5[i * 2] + (unsigned int)md5[i * 2 + 1]) % 62];
    }
    out[8] = '\0';
}

/* Parse dvrip://user:pass@host:port/ch=1&stream=Main */
static inline int dvrip_parse_url(const char *url, DvripUrl *out) {
    memset(out, 0, sizeof(*out));
    out->port = 34567;
    out->channel = 0;
    snprintf(out->user, sizeof(out->user), "admin");
    snprintf(out->stream, sizeof(out->stream), "Extra1");

    if (strncmp(url, "dvrip://", 8) != 0) return -1;
    const char *p = url + 8;
    const char *slash = strchr(p, '/');
    char auth_host[256];
    size_t ah_len = slash ? (size_t)(slash - p) : strlen(p);
    if (ah_len >= sizeof(auth_host)) ah_len = sizeof(auth_host) - 1;
    memcpy(auth_host, p, ah_len);
    auth_host[ah_len] = '\0';

    char *at = strrchr(auth_host, '@');
    char *hostport = auth_host;
    if (at) {
        *at = '\0';
        hostport = at + 1;
        char *colon = strchr(auth_host, ':');
        if (colon) {
            *colon = '\0';
            snprintf(out->user, sizeof(out->user), "%s", auth_host);
            snprintf(out->pass, sizeof(out->pass), "%s", colon + 1);
        } else {
            snprintf(out->user, sizeof(out->user), "%s", auth_host);
        }
    }

    char *hp_colon = strrchr(hostport, ':');
    if (hp_colon) {
        *hp_colon = '\0';
        out->port = atoi(hp_colon + 1);
        if (out->port <= 0) out->port = 34567;
    }
    snprintf(out->host, sizeof(out->host), "%s", hostport);
    if (!out->host[0]) return -1;

    if (slash) {
        const char *q = slash + 1;
        const char *chp = strstr(q, "ch=");
        if (chp) {
            int c = atoi(chp + 3);
            if (c >= 1) out->channel = c - 1;
        }
        const char *stp = strstr(q, "stream=");
        if (stp) {
            stp += 7;
            if (strncasecmp(stp, "main", 4) == 0 || *stp == '0') {
                snprintf(out->stream, sizeof(out->stream), "Main");
            } else {
                snprintf(out->stream, sizeof(out->stream), "Extra1");
            }
        }
    }
    return 0;
}

static inline int dvrip_tcp_connect(const char *host, int port, int timeout_ms) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        struct hostent *he = gethostbyname(host);
        if (!he || !he->h_addr_list[0]) return -1;
        memcpy(&sa.sin_addr, he->h_addr_list[0], 4);
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int rcvbuf = 256 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static inline int dvrip_send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static inline int dvrip_recv_all(int fd, void *buf, size_t len, int (*abort_cb)(void *), void *opaque) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        if (abort_cb && abort_cb(opaque)) return -2;
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (abort_cb && abort_cb(opaque)) return -2;
                return -1;
            }
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static inline int dvrip_send_json(int fd, uint16_t msg_id, uint32_t sid, uint32_t seq, const char *json) {
    size_t jlen = strlen(json);
    uint8_t hdr[20];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 0xFF;
    hdr[4] = (uint8_t)(sid & 0xFF);
    hdr[5] = (uint8_t)((sid >> 8) & 0xFF);
    hdr[6] = (uint8_t)((sid >> 16) & 0xFF);
    hdr[7] = (uint8_t)((sid >> 24) & 0xFF);
    hdr[8] = (uint8_t)(seq & 0xFF);
    hdr[9] = (uint8_t)((seq >> 8) & 0xFF);
    hdr[10] = (uint8_t)((seq >> 16) & 0xFF);
    hdr[11] = (uint8_t)((seq >> 24) & 0xFF);
    hdr[14] = (uint8_t)(msg_id & 0xFF);
    hdr[15] = (uint8_t)((msg_id >> 8) & 0xFF);
    uint32_t blen = (uint32_t)(jlen + 1);
    hdr[16] = (uint8_t)(blen & 0xFF);
    hdr[17] = (uint8_t)((blen >> 8) & 0xFF);
    hdr[18] = (uint8_t)((blen >> 16) & 0xFF);
    hdr[19] = (uint8_t)((blen >> 24) & 0xFF);
    if (dvrip_send_all(fd, hdr, 20) != 0) return -1;
    if (dvrip_send_all(fd, json, jlen) != 0) return -1;
    char nl = '\n';
    return dvrip_send_all(fd, &nl, 1);
}

static inline int dvrip_recv_pkt(int fd, uint32_t *out_sid, uint16_t *out_mid,
                                 uint8_t *payload, size_t max_len, size_t *out_len,
                                 int (*abort_cb)(void *), void *opaque) {
    uint8_t hdr[20];
    int r = dvrip_recv_all(fd, hdr, 20, abort_cb, opaque);
    if (r != 0) return r;
    uint32_t sid = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) | ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
    uint16_t mid = (uint16_t)hdr[14] | ((uint16_t)hdr[15] << 8);
    uint32_t plen = (uint32_t)hdr[16] | ((uint32_t)hdr[17] << 8) | ((uint32_t)hdr[18] << 16) | ((uint32_t)hdr[19] << 24);
    if (out_sid) *out_sid = sid;
    if (out_mid) *out_mid = mid;
    if (plen > max_len) return -1;
    if (plen > 0) {
        r = dvrip_recv_all(fd, payload, plen, abort_cb, opaque);
        if (r != 0) return r;
    }
    if (out_len) *out_len = plen;
    return 0;
}

static inline void dvrip_close(DvripClient *c) {
    if (c->ctrl_fd >= 0) {
        char stop_json[256];
        snprintf(stop_json, sizeof(stop_json),
                 "{\"Name\":\"OPMonitor\",\"OPMonitor\":{\"Action\":\"Stop\",\"Parameter\":"
                 "{\"Channel\":%d,\"CombinMode\":\"NONE\",\"StreamType\":\"%s\",\"TransMode\":\"TCP\"}},"
                 "\"SessionID\":\"0x%08x\"}",
                 c->u.channel, c->u.stream, c->sid);
        dvrip_send_json(c->ctrl_fd, 1410, c->sid, c->seq++, stop_json);
        close(c->ctrl_fd);
        c->ctrl_fd = -1;
    }
    if (c->media_fd >= 0) {
        close(c->media_fd);
        c->media_fd = -1;
    }
    free(c->buf);
    c->buf = NULL;
    c->len = c->cap = 0;
}

static inline int dvrip_open(DvripClient *c, const char *url,
                             int (*abort_cb)(void *), void *opaque) {
    memset(c, 0, sizeof(*c));
    c->ctrl_fd = -1;
    c->media_fd = -1;
    if (dvrip_parse_url(url, &c->u) != 0) return -1;

    c->ctrl_fd = dvrip_tcp_connect(c->u.host, c->u.port, 3000);
    if (c->ctrl_fd < 0) return -1;

    char hash[9];
    dvrip_sofia_hash(c->u.pass, hash);
    char req[256];
    snprintf(req, sizeof(req),
             "{\"EncryptType\":\"MD5\",\"LoginType\":\"DVRIP-Web\",\"PassWord\":\"%s\",\"UserName\":\"%s\"}",
             hash, c->u.user);
    if (dvrip_send_json(c->ctrl_fd, 1000, 0, c->seq++, req) != 0) {
        dvrip_close(c);
        return -1;
    }

    uint8_t resp[2048];
    size_t rlen = 0;
    uint16_t rmid = 0;
    if (dvrip_recv_pkt(c->ctrl_fd, &c->sid, &rmid, resp, sizeof(resp) - 1, &rlen, abort_cb, opaque) != 0 ||
        rmid != 1001 || c->sid == 0) {
        dvrip_close(c);
        return -1;
    }
    resp[rlen] = '\0';
    if (!strstr((char *)resp, "\"Ret\" : 100") && !strstr((char *)resp, "\"Ret\":100")) {
        dvrip_close(c);
        return -1;
    }

    /* Open media socket and Claim stream */
    c->media_fd = dvrip_tcp_connect(c->u.host, c->u.port, 3000);
    if (c->media_fd < 0) {
        dvrip_close(c);
        return -1;
    }

    /* Set shorter 1.5s recv timeout on media socket so abort_cb checks stay responsive */
    struct timeval tv = { 1, 500000 };
    setsockopt(c->media_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    snprintf(req, sizeof(req),
             "{\"Name\":\"OPMonitor\",\"OPMonitor\":{\"Action\":\"Claim\",\"Parameter\":"
             "{\"Channel\":%d,\"CombinMode\":\"NONE\",\"StreamType\":\"%s\",\"TransMode\":\"TCP\"}},"
             "\"SessionID\":\"0x%08x\"}",
             c->u.channel, c->u.stream, c->sid);
    if (dvrip_send_json(c->media_fd, 1413, c->sid, 0, req) != 0 ||
        dvrip_recv_pkt(c->media_fd, NULL, &rmid, resp, sizeof(resp) - 1, &rlen, abort_cb, opaque) != 0) {
        dvrip_close(c);
        return -1;
    }

    snprintf(req, sizeof(req),
             "{\"Name\":\"OPMonitor\",\"OPMonitor\":{\"Action\":\"Start\",\"Parameter\":"
             "{\"Channel\":%d,\"CombinMode\":\"NONE\",\"StreamType\":\"%s\",\"TransMode\":\"TCP\"}},"
             "\"SessionID\":\"0x%08x\"}",
             c->u.channel, c->u.stream, c->sid);
    if (dvrip_send_json(c->ctrl_fd, 1410, c->sid, c->seq++, req) != 0 ||
        dvrip_recv_pkt(c->ctrl_fd, NULL, &rmid, resp, sizeof(resp) - 1, &rlen, abort_cb, opaque) != 0) {
        dvrip_close(c);
        return -1;
    }

    c->cap = 512 * 1024;
    c->buf = malloc(c->cap);
    if (!c->buf) {
        dvrip_close(c);
        return -1;
    }
    c->len = 0;
    c->last_ka_ms = dvrip_now_ms();
    return 0;
}

static inline void dvrip_maybe_keepalive(DvripClient *c) {
    int64_t now = dvrip_now_ms();
    if (now - c->last_ka_ms >= 15000) {
        char ka[128];
        snprintf(ka, sizeof(ka), "{\"Name\":\"KeepAlive\",\"SessionID\":\"0x%08x\"}", c->sid);
        dvrip_send_json(c->ctrl_fd, 1006, c->sid, c->seq++, ka);
        /* Drain any keepalive reply non-blocking */
        uint8_t tmp[512];
        while (recv(c->ctrl_fd, tmp, sizeof(tmp), MSG_DONTWAIT) > 0) { }
        c->last_ka_ms = now;
    }
}

/*
 * Read next complete H.264 Annex-B video frame into out_buf (up to max_out).
 * Returns frame length (>0) on success, -1 on error/disconnect, -2 on abort.
 */
static inline int dvrip_read_frame(DvripClient *c, uint8_t *out_buf, size_t max_out,
                                   int *out_is_key, int (*abort_cb)(void *), void *opaque) {
    dvrip_maybe_keepalive(c);

    for (;;) {
        /* 1) Try to parse a complete frame from c->buf */
        while (c->len >= 8) {
            if (c->buf[0] != 0x00 || c->buf[1] != 0x00 || c->buf[2] != 0x01) {
                size_t pos = 1;
                while (pos + 2 < c->len &&
                       !(c->buf[pos] == 0x00 && c->buf[pos + 1] == 0x00 && c->buf[pos + 2] == 0x01)) {
                    pos++;
                }
                if (pos + 2 >= c->len) {
                    c->len = 0;
                    break;
                }
                memmove(c->buf, c->buf + pos, c->len - pos);
                c->len -= pos;
                continue;
            }

            uint8_t tag = c->buf[3];
            if (tag == 0xFC) {
                /* I-frame: 16-byte header */
                if (c->len < 16) break;
                uint32_t flen = (uint32_t)c->buf[12] | ((uint32_t)c->buf[13] << 8)
                              | ((uint32_t)c->buf[14] << 16) | ((uint32_t)c->buf[15] << 24);
                if (flen > 400 * 1024) { c->len = 0; break; }
                if (c->len < 16 + flen) break;

                c->fps = c->buf[5];
                c->width = (int)c->buf[6] * 8;
                c->height = (int)c->buf[7] * 8;

                int ret_len = (flen <= max_out) ? (int)flen : -1;
                if (ret_len > 0) {
                    memcpy(out_buf, c->buf + 16, flen);
                    if (out_is_key) *out_is_key = 1;
                }
                size_t rem = c->len - (16 + flen);
                if (rem > 0) memmove(c->buf, c->buf + 16 + flen, rem);
                c->len = rem;
                if (ret_len > 0) return ret_len;
            } else if (tag == 0xFD) {
                /* P-frame: 8-byte header */
                uint32_t flen = (uint32_t)c->buf[4] | ((uint32_t)c->buf[5] << 8)
                              | ((uint32_t)c->buf[6] << 16) | ((uint32_t)c->buf[7] << 24);
                if (flen > 400 * 1024) { c->len = 0; break; }
                if (c->len < 8 + flen) break;

                int ret_len = (flen <= max_out) ? (int)flen : -1;
                if (ret_len > 0) {
                    memcpy(out_buf, c->buf + 8, flen);
                    if (out_is_key) *out_is_key = 0;
                }
                size_t rem = c->len - (8 + flen);
                if (rem > 0) memmove(c->buf, c->buf + 8 + flen, rem);
                c->len = rem;
                if (ret_len > 0) return ret_len;
            } else if (tag == 0xFA) {
                /* Audio: 8-byte header, skip */
                uint16_t flen = (uint16_t)c->buf[6] | ((uint16_t)c->buf[7] << 8);
                if (c->len < 8 + (size_t)flen) break;
                size_t rem = c->len - (8 + flen);
                if (rem > 0) memmove(c->buf, c->buf + 8 + flen, rem);
                c->len = rem;
            } else if (tag == 0xF9) {
                /* Info: 16-byte header, skip */
                if (c->len < 16) break;
                uint32_t flen = (uint32_t)c->buf[12] | ((uint32_t)c->buf[13] << 8)
                              | ((uint32_t)c->buf[14] << 16) | ((uint32_t)c->buf[15] << 24);
                if (flen > 64 * 1024) { c->len = 0; break; }
                if (c->len < 16 + flen) break;
                size_t rem = c->len - (16 + flen);
                if (rem > 0) memmove(c->buf, c->buf + 16 + flen, rem);
                c->len = rem;
            } else {
                memmove(c->buf, c->buf + 4, c->len - 4);
                c->len -= 4;
            }
        }

        /* 2) Receive next DVRIP media packet (mid=1412) */
        if (c->len > c->cap - 65536) {
            c->len = 0; /* safety reset on overflow */
        }
        uint16_t mid = 0;
        size_t plen = 0;
        int r = dvrip_recv_pkt(c->media_fd, NULL, &mid,
                               c->buf + c->len, c->cap - c->len, &plen,
                               abort_cb, opaque);
        if (r != 0) return r;
        if (mid == 1412) {
            c->len += plen;
        }
    }
}

#endif
