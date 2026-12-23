#ifndef MAG_TS_MUX_H
#define MAG_TS_MUX_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#define TS_PKT_SIZE 188
#define TS_UDP_PKTS 7
#define TS_PID_PAT  0x0000
#define TS_PID_PMT  0x1000
#define TS_PID_VID  0x0100

static inline uint32_t ts_crc32_mpeg(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i] << 24;
        for (int b = 0; b < 8; b++) {
            if (crc & 0x80000000u) crc = (crc << 1) ^ 0x04C11DB7u;
            else crc <<= 1;
        }
    }
    return crc;
}

typedef struct {
    int sock;
    struct sockaddr_in dst;
    uint8_t cc_pat;
    uint8_t cc_pmt;
    uint8_t cc_vid;
    uint8_t udp_buf[TS_PKT_SIZE * TS_UDP_PKTS];
    int udp_used;
    int pkts_since_pace;
} TsMux;

static inline int tsmux_init(TsMux *m, const char *ip, int port) {
    memset(m, 0, sizeof(*m));
    m->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (m->sock < 0) return -1;
    int sndbuf = 512 * 1024;
    setsockopt(m->sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    m->dst.sin_family = AF_INET;
    m->dst.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &m->dst.sin_addr) != 1) {
        close(m->sock);
        m->sock = -1;
        return -1;
    }
    return 0;
}

static inline void tsmux_close(TsMux *m) {
    if (m->sock >= 0) {
        close(m->sock);
        m->sock = -1;
    }
}

static inline void tsmux_flush(TsMux *m) {
    if (m->udp_used > 0 && m->sock >= 0) {
        ssize_t r = sendto(m->sock, m->udp_buf, (size_t)m->udp_used, 0,
                           (struct sockaddr *)&m->dst, sizeof(m->dst));
        (void)r;
        m->udp_used = 0;
        m->pkts_since_pace++;
        if (m->pkts_since_pace >= 32) {
            m->pkts_since_pace = 0;
            usleep(100);
        }
    }
}

static inline void tsmux_emit_pkt(TsMux *m, const uint8_t pkt[TS_PKT_SIZE]) {
    memcpy(m->udp_buf + m->udp_used, pkt, TS_PKT_SIZE);
    m->udp_used += TS_PKT_SIZE;
    if (m->udp_used >= TS_PKT_SIZE * TS_UDP_PKTS) {
        tsmux_flush(m);
    }
}

static inline void tsmux_send_pat_pmt(TsMux *m) {
    uint8_t pkt[TS_PKT_SIZE];

    /* PAT */
    memset(pkt, 0xFF, sizeof(pkt));
    pkt[0] = 0x47;
    pkt[1] = 0x40 | ((TS_PID_PAT >> 8) & 0x1F);
    pkt[2] = TS_PID_PAT & 0xFF;
    pkt[3] = 0x10 | (m->cc_pat++ & 0x0F);
    pkt[4] = 0x00;
    uint8_t *s = pkt + 5;
    s[0] = 0x00;
    s[1] = 0xB0; s[2] = 0x0D;
    s[3] = 0x00; s[4] = 0x01;
    s[5] = 0xC1;
    s[6] = 0x00; s[7] = 0x00;
    s[8] = 0x00; s[9] = 0x01;
    s[10] = 0xE0 | ((TS_PID_PMT >> 8) & 0x1F);
    s[11] = TS_PID_PMT & 0xFF;
    uint32_t crc = ts_crc32_mpeg(s, 12);
    s[12] = (uint8_t)(crc >> 24);
    s[13] = (uint8_t)(crc >> 16);
    s[14] = (uint8_t)(crc >> 8);
    s[15] = (uint8_t)(crc);
    tsmux_emit_pkt(m, pkt);

    /* PMT */
    memset(pkt, 0xFF, sizeof(pkt));
    pkt[0] = 0x47;
    pkt[1] = 0x40 | ((TS_PID_PMT >> 8) & 0x1F);
    pkt[2] = TS_PID_PMT & 0xFF;
    pkt[3] = 0x10 | (m->cc_pmt++ & 0x0F);
    pkt[4] = 0x00;
    s = pkt + 5;
    s[0] = 0x02;
    s[1] = 0xB0; s[2] = 0x12;
    s[3] = 0x00; s[4] = 0x01;
    s[5] = 0xC1;
    s[6] = 0x00; s[7] = 0x00;
    s[8] = 0xE0 | ((TS_PID_VID >> 8) & 0x1F);
    s[9] = TS_PID_VID & 0xFF;
    s[10] = 0xF0; s[11] = 0x00;
    s[12] = 0x1B; /* H.264 / AVC */
    s[13] = 0xE0 | ((TS_PID_VID >> 8) & 0x1F);
    s[14] = TS_PID_VID & 0xFF;
    s[15] = 0xF0; s[16] = 0x00;
    crc = ts_crc32_mpeg(s, 17);
    s[17] = (uint8_t)(crc >> 24);
    s[18] = (uint8_t)(crc >> 16);
    s[19] = (uint8_t)(crc >> 8);
    s[20] = (uint8_t)(crc);
    tsmux_emit_pkt(m, pkt);
}

static inline void tsmux_send_h264(TsMux *m, const uint8_t *es, size_t es_len,
                                   uint64_t pts90k, int is_key) {
    if (!es || es_len == 0) return;

    static const uint8_t AUD[6] = { 0x00, 0x00, 0x00, 0x01, 0x09, 0xF0 };
    int prepend_aud = 1;
    if (es_len >= 5 && es[0] == 0 && es[1] == 0 &&
        ((es[2] == 1 && (es[3] & 0x1F) == 9) ||
         (es[2] == 0 && es[3] == 1 && (es[4] & 0x1F) == 9))) {
        prepend_aud = 0;
    }

    uint8_t pes_hdr[14];
    pes_hdr[0] = 0x00; pes_hdr[1] = 0x00; pes_hdr[2] = 0x01;
    pes_hdr[3] = 0xE0;
    pes_hdr[4] = 0x00; pes_hdr[5] = 0x00;
    pes_hdr[6] = 0x80;
    pes_hdr[7] = 0x80;
    pes_hdr[8] = 5;
    uint64_t p = (pts90k + 18000ULL) & 0x1FFFFFFFFULL; /* PTS = PCR + 200ms decoding lead */
    uint64_t pcr_val = pts90k & 0x1FFFFFFFFULL;
    pes_hdr[9]  = (uint8_t)(0x21 | ((p >> 29) & 0x0E));
    pes_hdr[10] = (uint8_t)((p >> 22) & 0xFF);
    pes_hdr[11] = (uint8_t)(0x01 | ((p >> 14) & 0xFE));
    pes_hdr[12] = (uint8_t)((p >> 7) & 0xFF);
    pes_hdr[13] = (uint8_t)(0x01 | ((p << 1) & 0xFE));

    size_t total = sizeof(pes_hdr) + (prepend_aud ? sizeof(AUD) : 0) + es_len;
    size_t pos = 0;
    int first = 1;

    while (pos < total) {
        uint8_t pkt[TS_PKT_SIZE];
        size_t rem = total - pos;
        int need_pcr = first;
        int hdr_len = 4;
        int adapt_len = 0;

        if (need_pcr) {
            int max_pay = TS_PKT_SIZE - 4 - 8;
            if ((int)rem < max_pay) adapt_len = TS_PKT_SIZE - 4 - (int)rem;
            else adapt_len = 8;
        } else if ((int)rem < TS_PKT_SIZE - 4) {
            adapt_len = TS_PKT_SIZE - 4 - (int)rem;
        }

        pkt[0] = 0x47;
        pkt[1] = (uint8_t)((first ? 0x40 : 0x00) | ((TS_PID_VID >> 8) & 0x1F));
        pkt[2] = (uint8_t)(TS_PID_VID & 0xFF);
        pkt[3] = (uint8_t)((adapt_len > 0 ? 0x30 : 0x10) | (m->cc_vid++ & 0x0F));

        if (adapt_len > 0) {
            pkt[4] = (uint8_t)(adapt_len - 1);
            if (adapt_len >= 2) {
                pkt[5] = (uint8_t)((need_pcr ? 0x10 : 0x00) | (is_key && first ? 0x40 : 0x00));
                int fill_start = 6;
                if (need_pcr && adapt_len >= 8) {
                    uint64_t pcr_base = pcr_val;
                    pkt[6]  = (uint8_t)(pcr_base >> 25);
                    pkt[7]  = (uint8_t)(pcr_base >> 17);
                    pkt[8]  = (uint8_t)(pcr_base >> 9);
                    pkt[9]  = (uint8_t)(pcr_base >> 1);
                    pkt[10] = (uint8_t)(((pcr_base & 1) << 7) | 0x7E);
                    pkt[11] = 0x00;
                    fill_start = 12;
                }
                for (int k = fill_start; k < 4 + adapt_len; k++) pkt[k] = 0xFF;
            }
            hdr_len = 4 + adapt_len;
        }

        size_t pay = (size_t)(TS_PKT_SIZE - hdr_len);
        size_t written = 0;
        while (written < pay && pos < total) {
            uint8_t *dst = pkt + hdr_len + written;
            size_t take = pay - written;
            if (pos < sizeof(pes_hdr)) {
                size_t a = sizeof(pes_hdr) - pos;
                if (a > take) a = take;
                memcpy(dst, pes_hdr + pos, a);
                pos += a; written += a;
            } else if (prepend_aud && pos < sizeof(pes_hdr) + sizeof(AUD)) {
                size_t off = pos - sizeof(pes_hdr);
                size_t a = sizeof(AUD) - off;
                if (a > take) a = take;
                memcpy(dst, AUD + off, a);
                pos += a; written += a;
            } else {
                size_t off = pos - sizeof(pes_hdr) - (prepend_aud ? sizeof(AUD) : 0);
                size_t a = es_len - off;
                if (a > take) a = take;
                memcpy(dst, es + off, a);
                pos += a; written += a;
            }
        }
        tsmux_emit_pkt(m, pkt);
        first = 0;
    }
}

#endif
