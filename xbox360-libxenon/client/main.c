/*
 * FactorioXboxClient (libxenon / XeLL open-source edition)
 * Runs on Xbox 360 Freeboot via XeLL (no proprietary XDK needed!)
 * Uses lwIP RAW API (TCP:36000 for MJPEG video, UDP:36001 for gamepad + rumble).
 *
 * Build in Linux / Docker (free60/libxenon:latest).
 * Config file on USB/HDD root: uda:/fx36.ini or sda:/fx36.ini
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <xenos/xenos.h>
#include <console/console.h>
#include <usb/usbmain.h>
#include <input/input.h>
#include <network/network.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <lwip/ip_addr.h>
#include <lwip/pbuf.h>
#include <ppc/cache.h>
#include <time/time.h>
#include <xenon_smc/xenon_smc.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"

#include "../../protocol/fx36_protocol.h"

static char   g_phoneIpStr[64] = "192.168.1.100";
static fx_u16 g_videoPort      = FX36_VIDEO_PORT;
static fx_u16 g_inputPort      = FX36_INPUT_PORT;

/* ---- Xenos Tiled Framebuffer ---- */
struct ati_fb_info {
    uint32_t unknown1[4];
    uint32_t base;
    uint32_t unknown2[8];
    uint32_t width;
    uint32_t height;
} __attribute__((__packed__));

static inline void fb_pset_tiled(uint32_t *fb, int stride, int x, int y, uint32_t bgra) {
    uint32_t idx = (((y >> 5) * 32 * stride + ((x >> 5) << 10)
        + (x & 3) + ((y & 1) << 2) + (((x & 31) >> 2) << 3) + (((y & 31) >> 1) << 6))
        ^ ((y & 8) << 2));
    fb[idx] = bgra;
}

/* ---- TCP MJPEG Stream Receiver State Machine ---- */
enum { TCP_STATE_DISCONNECTED = 0, TCP_STATE_CONNECTING = 1, TCP_STATE_CONNECTED = 2 };

static struct tcp_pcb *g_tcpPcb      = NULL;
static volatile int    g_tcpState    = TCP_STATE_DISCONNECTED;

static unsigned char   g_hdrBuf[sizeof(FX36_VideoHeader)];
static unsigned int    g_hdrPos      = 0;
static unsigned char  *g_rxBuf       = NULL;
static unsigned int    g_rxExpected  = 0;
static unsigned int    g_rxPos       = 0;

static unsigned char  *g_readyBuf    = NULL;
static unsigned int    g_readySize   = 0;
static volatile int    g_hasFrame    = 0;

static void reset_rx_parser(void) {
    g_hdrPos     = 0;
    g_rxExpected = 0;
    g_rxPos      = 0;
}

static void close_tcp(struct tcp_pcb *pcb) {
    if (pcb) {
        tcp_arg(pcb, NULL);
        tcp_recv(pcb, NULL);
        tcp_err(pcb, NULL);
        tcp_close(pcb);
    }
    g_tcpPcb   = NULL;
    g_tcpState = TCP_STATE_DISCONNECTED;
    reset_rx_parser();
}

static void on_tcp_err(void *arg, err_t err) {
    (void)arg;
    (void)err;
    /* pcb is already freed by lwIP on error */
    g_tcpPcb   = NULL;
    g_tcpState = TCP_STATE_DISCONNECTED;
    reset_rx_parser();
}

static void feed_stream_bytes(const unsigned char *data, unsigned int len) {
    unsigned int off = 0;
    while (off < len) {
        if (g_rxExpected == 0) {
            unsigned int need = (unsigned int)sizeof(FX36_VideoHeader) - g_hdrPos;
            unsigned int take = (len - off < need) ? (len - off) : need;
            memcpy(g_hdrBuf + g_hdrPos, data + off, take);
            g_hdrPos += take;
            off += take;

            if (g_hdrPos == sizeof(FX36_VideoHeader)) {
                FX36_VideoHeader hdr;
                memcpy(&hdr, g_hdrBuf, sizeof(hdr));
                fx_u32 magic = ntohl(hdr.magic);
                fx_u32 size  = ntohl(hdr.payloadSize);
                if (magic != FX36_MAGIC_VIDEO || size == 0 || size > FX36_MAX_FRAME_BYTES) {
                    /* Stream desynced -> force reconnect */
                    if (g_tcpPcb) close_tcp(g_tcpPcb);
                    return;
                }
                g_rxExpected = size;
                g_rxPos      = 0;
            }
        } else {
            unsigned int need = g_rxExpected - g_rxPos;
            unsigned int take = (len - off < need) ? (len - off) : need;
            memcpy(g_rxBuf + g_rxPos, data + off, take);
            g_rxPos += take;
            off += take;

            if (g_rxPos == g_rxExpected) {
                memcpy(g_readyBuf, g_rxBuf, g_rxExpected);
                g_readySize = g_rxExpected;
                g_hasFrame  = 1;
                reset_rx_parser();
            }
        }
    }
}

static err_t on_tcp_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    (void)arg;
    if (err != ERR_OK || p == NULL) {
        if (p) pbuf_free(p);
        close_tcp(tpcb);
        return ERR_OK;
    }

    struct pbuf *q;
    for (q = p; q != NULL; q = q->next) {
        if (g_tcpState != TCP_STATE_CONNECTED) break;
        feed_stream_bytes((const unsigned char *)q->payload, q->len);
    }

    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static err_t on_tcp_connected(void *arg, struct tcp_pcb *tpcb, err_t err) {
    (void)arg;
    if (err != ERR_OK) {
        close_tcp(tpcb);
        return ERR_OK;
    }
    g_tcpState = TCP_STATE_CONNECTED;
    reset_rx_parser();
    tcp_recv(tpcb, on_tcp_recv);
    return ERR_OK;
}

/* ---- UDP Rumble Callback ---- */
static void on_udp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                        ip_addr_t *addr, u16_t port) {
    (void)arg; (void)pcb; (void)addr; (void)port;
    if (!p) return;
    if (p->tot_len >= sizeof(FX36_RumblePacket)) {
        FX36_RumblePacket rmb;
        pbuf_copy_partial(p, &rmb, sizeof(rmb), 0);
        if (ntohl(rmb.magic) == FX36_MAGIC_RUMBLE) {
            set_controller_rumble(0, (uint8_t)(ntohs(rmb.leftMotor) >> 8),
                                     (uint8_t)(ntohs(rmb.rightMotor) >> 8));
        }
    }
    pbuf_free(p);
}

/* ---- Helpers ---- */
static void trim_line(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static void load_config(void) {
    const char *paths[] = { "uda:/fx36.ini", "sda:/fx36.ini", "dvd:/fx36.ini", NULL };
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            trim_line(line);
            if (line[0] == '#' || line[0] == ';' || line[0] == '\0') continue;
            if (strncmp(line, "ip=", 3) == 0) {
                strncpy(g_phoneIpStr, line + 3, sizeof(g_phoneIpStr) - 1);
                g_phoneIpStr[sizeof(g_phoneIpStr) - 1] = '\0';
            } else if (strncmp(line, "video_port=", 11) == 0) {
                g_videoPort = (fx_u16)atoi(line + 11);
            } else if (strncmp(line, "input_port=", 11) == 0) {
                g_inputPort = (fx_u16)atoi(line + 11);
            }
        }
        fclose(f);
        printf("[FX36] Loaded config from %s -> %s:%u\n", paths[i], g_phoneIpStr, g_videoPort);
        return;
    }
    printf("[FX36] Using default IP %s:%u (put fx36.ini on USB root to change)\n", g_phoneIpStr, g_videoPort);
}

static fx_u16 pack_buttons(const struct controller_data_s *c) {
    fx_u16 b = 0;
    if (c->up)    b |= FX36_BTN_DPAD_UP;
    if (c->down)  b |= FX36_BTN_DPAD_DOWN;
    if (c->left)  b |= FX36_BTN_DPAD_LEFT;
    if (c->right) b |= FX36_BTN_DPAD_RIGHT;
    if (c->start) b |= FX36_BTN_START;
    if (c->back)  b |= FX36_BTN_BACK;
    if (c->s1_z)  b |= FX36_BTN_LEFT_THUMB;
    if (c->s2_z)  b |= FX36_BTN_RIGHT_THUMB;
    if (c->lb)    b |= FX36_BTN_LEFT_SHOULDER;
    if (c->rb)    b |= FX36_BTN_RIGHT_SHOULDER;
    if (c->a)     b |= FX36_BTN_A;
    if (c->b)     b |= FX36_BTN_B;
    if (c->x)     b |= FX36_BTN_X;
    if (c->y)     b |= FX36_BTN_Y;
    return b;
}

int main(void) {
    xenos_init(VIDEO_MODE_AUTO);
    console_init();
    usb_init();
    usb_do_poll();

    printf("\n=== Factorio Xbox 360 Stream Client (libxenon / XeLL) ===\n");
    printf("[FX36] Initializing network (DHCP)...\n");
    network_init();
    network_print_config();

    load_config();

    int ipA = 192, ipB = 168, ipC = 1, ipD = 100;
    sscanf(g_phoneIpStr, "%d.%d.%d.%d", &ipA, &ipB, &ipC, &ipD);
    ip_addr_t phoneIp;
    IP4_ADDR(&phoneIp, ipA, ipB, ipC, ipD);

    struct ati_fb_info *ai = (struct ati_fb_info *)0xec806100ULL;
    uint32_t *fb = (uint32_t *)(uintptr_t)(ai->base | 0x80000000U);
    int fbW = (int)ai->width;
    int fbH = (int)ai->height;
    int fbStride = ((fbW + 31) >> 5) << 5;
    int fbHPad   = ((fbH + 31) >> 5) << 5;
    int fbBytes  = fbStride * fbHPad * 4;

    g_rxBuf    = (unsigned char *)malloc(FX36_MAX_FRAME_BYTES);
    g_readyBuf = (unsigned char *)malloc(FX36_MAX_FRAME_BYTES);
    if (!g_rxBuf || !g_readyBuf) {
        printf("[FX36] Out of memory!\n");
        return 1;
    }

    struct udp_pcb *udpPcb = udp_new();
    if (udpPcb) {
        udp_bind(udpPcb, IP_ADDR_ANY, 0);
        udp_recv(udpPcb, on_udp_recv, NULL);
    }

    fx_u32 inputSeq = 0;
    int consoleActive = 1;
    int reconnectTicks = 0;

    while (1) {
        network_poll();
        usb_do_poll();

        /* Manage TCP connection */
        if (g_tcpState == TCP_STATE_DISCONNECTED) {
            if (!consoleActive) {
                console_init();
                consoleActive = 1;
                printf("[FX36] Disconnected. Reconnecting to %s:%u ...\n", g_phoneIpStr, g_videoPort);
            }
            if (++reconnectTicks >= 100) {
                reconnectTicks = 0;
                g_tcpPcb = tcp_new();
                if (g_tcpPcb) {
                    g_tcpState = TCP_STATE_CONNECTING;
                    tcp_err(g_tcpPcb, on_tcp_err);
                    if (tcp_connect(g_tcpPcb, &phoneIp, g_videoPort, on_tcp_connected) != ERR_OK) {
                        close_tcp(g_tcpPcb);
                    }
                }
            }
            udelay(10000);
            continue;
        }

        if (g_tcpState == TCP_STATE_CONNECTED && consoleActive) {
            console_close();
            consoleActive = 0;
        }

        /* 1. Read Controller 0 & Send Input Packet via UDP */
        struct controller_data_s c;
        if (get_controller_data(&c, 0)) {
            if (c.lb && c.rb && c.back && c.start) {
                close_tcp(g_tcpPcb);
                if (udpPcb) udp_remove(udpPcb);
                xenon_smc_power_reboot();
                return 0;
            }
            if (udpPcb) {
                struct pbuf *pb = pbuf_alloc(PBUF_TRANSPORT, sizeof(FX36_InputPacket), PBUF_RAM);
                if (pb) {
                    FX36_InputPacket pkt;
                    pkt.magic        = htonl(FX36_MAGIC_INPUT);
                    pkt.seq          = htonl(++inputSeq);
                    pkt.buttons      = htons(pack_buttons(&c));
                    pkt.leftTrigger  = c.lt;
                    pkt.rightTrigger = c.rt;
                    pkt.thumbLX      = (fx_i16)htons((fx_u16)c.s1_x);
                    pkt.thumbLY      = (fx_i16)htons((fx_u16)c.s1_y);
                    pkt.thumbRX      = (fx_i16)htons((fx_u16)c.s2_x);
                    pkt.thumbRY      = (fx_i16)htons((fx_u16)c.s2_y);
                    pkt.reserved     = 0;
                    memcpy(pb->payload, &pkt, sizeof(pkt));
                    udp_sendto(udpPcb, pb, &phoneIp, g_inputPort);
                    pbuf_free(pb);
                }
            }
        }

        /* 2. Decode & Blit Latest JPEG Frame */
        if (g_hasFrame) {
            unsigned int sz = g_readySize;
            g_hasFrame = 0;
            int w = 0, h = 0, comp = 0;
            unsigned char *rgba = stbi_load_from_memory(g_readyBuf, (int)sz, &w, &h, &comp, 4);
            if (rgba) {
                for (int y = 0; y < fbH; y++) {
                    int sy = (y * h) / fbH;
                    const unsigned char *srcRow = rgba + (sy * w * 4);
                    for (int x = 0; x < fbW; x++) {
                        int sx = (x * w) / fbW;
                        const unsigned char *p = srcRow + (sx * 4);
                        uint32_t bgra = ((uint32_t)p[2] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[0] << 8);
                        fb_pset_tiled(fb, fbStride, x, y, bgra);
                    }
                }
                memdcbst(fb, fbBytes);
                stbi_image_free(rgba);
            }
        } else {
            udelay(4000);
        }
    }

    return 0;
}
