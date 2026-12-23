/*
 * FactorioXboxClient (libxenon / XeLL open-source edition)
 * Runs on Xbox 360 Freeboot via XeLL (no proprietary XDK needed!)
 * Receives MJPEG video over TCP:36000 and sends gamepad input over UDP:36001.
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
#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <ppc/cache.h>
#include <time/time.h>
#include <xenon_smc/xenon_smc.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"

#include "../../protocol/fx36_protocol.h"

static char   g_phoneIp[64] = "192.168.1.100";
static fx_u16 g_videoPort   = FX36_VIDEO_PORT;
static fx_u16 g_inputPort   = FX36_INPUT_PORT;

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
                strncpy(g_phoneIp, line + 3, sizeof(g_phoneIp) - 1);
                g_phoneIp[sizeof(g_phoneIp) - 1] = '\0';
            } else if (strncmp(line, "video_port=", 11) == 0) {
                g_videoPort = (fx_u16)atoi(line + 11);
            } else if (strncmp(line, "input_port=", 11) == 0) {
                g_inputPort = (fx_u16)atoi(line + 11);
            }
        }
        fclose(f);
        printf("[FX36] Loaded config from %s -> %s:%u\n", paths[i], g_phoneIp, g_videoPort);
        return;
    }
    printf("[FX36] Using default IP %s:%u (put fx36.ini on USB root to change)\n", g_phoneIp, g_videoPort);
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

static int recv_exact(int sock, void *buf, int len) {
    char *p = (char *)buf;
    int total = 0;
    while (total < len) {
        network_poll();
        int r = lwip_recv(sock, p + total, len - total, 0);
        if (r <= 0) return 0;
        total += r;
    }
    return 1;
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

    struct ati_fb_info *ai = (struct ati_fb_info *)0xec806100ULL;
    uint32_t *fb = (uint32_t *)(uintptr_t)(ai->base | 0x80000000U);
    int fbW = (int)ai->width;
    int fbH = (int)ai->height;
    int fbStride = ((fbW + 31) >> 5) << 5;
    int fbHPad   = ((fbH + 31) >> 5) << 5;
    int fbBytes  = fbStride * fbHPad * 4;

    unsigned char *jpegBuf = (unsigned char *)malloc(FX36_MAX_FRAME_BYTES);
    if (!jpegBuf) {
        printf("[FX36] Out of memory!\n");
        return 1;
    }

    int udpSock = lwip_socket(AF_INET, SOCK_DGRAM, 0);
    int nonBlock = 1;
    lwip_ioctl(udpSock, FIONBIO, &nonBlock);

    struct sockaddr_in phoneInputAddr;
    memset(&phoneInputAddr, 0, sizeof(phoneInputAddr));
    phoneInputAddr.sin_family = AF_INET;
    phoneInputAddr.sin_port = htons(g_inputPort);
    phoneInputAddr.sin_addr.s_addr = inet_addr(g_phoneIp);

    fx_u32 inputSeq = 0;

    while (1) {
        printf("[FX36] Connecting to %s:%u ...\n", g_phoneIp, g_videoPort);
        int tcpSock = lwip_socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(g_videoPort);
        addr.sin_addr.s_addr = inet_addr(g_phoneIp);

        if (lwip_connect(tcpSock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            lwip_close(tcpSock);
            for (int i = 0; i < 60; i++) {
                network_poll();
                usb_do_poll();
                udelay(25000);
            }
            continue;
        }

        console_close();

        while (1) {
            network_poll();
            usb_do_poll();

            /* 1. Read Controller 0 & Send Input Packet */
            struct controller_data_s c;
            if (get_controller_data(&c, 0)) {
                if (c.lb && c.rb && c.back && c.start) {
                    lwip_close(tcpSock);
                    lwip_close(udpSock);
                    xenon_smc_power_reboot();
                    return 0;
                }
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
                lwip_sendto(udpSock, &pkt, sizeof(pkt), 0,
                            (struct sockaddr *)&phoneInputAddr, sizeof(phoneInputAddr));
            }

            /* 2. Check Rumble Feedback */
            FX36_RumblePacket rmb;
            struct sockaddr_in from;
            socklen_t fromLen = sizeof(from);
            int rcv = lwip_recvfrom(udpSock, &rmb, sizeof(rmb), 0, (struct sockaddr *)&from, &fromLen);
            if (rcv == (int)sizeof(rmb) && ntohl(rmb.magic) == FX36_MAGIC_RUMBLE) {
                set_controller_rumble(0, (uint8_t)(ntohs(rmb.leftMotor) >> 8),
                                         (uint8_t)(ntohs(rmb.rightMotor) >> 8));
            }

            /* 3. Receive & Decode Next JPEG Frame */
            FX36_VideoHeader hdr;
            if (!recv_exact(tcpSock, &hdr, sizeof(hdr))) break;

            fx_u32 magic = ntohl(hdr.magic);
            fx_u32 size  = ntohl(hdr.payloadSize);
            if (magic != FX36_MAGIC_VIDEO || size == 0 || size > FX36_MAX_FRAME_BYTES) break;
            if (!recv_exact(tcpSock, jpegBuf, (int)size)) break;

            int w = 0, h = 0, comp = 0;
            unsigned char *rgba = stbi_load_from_memory(jpegBuf, (int)size, &w, &h, &comp, 4);
            if (rgba) {
                for (int y = 0; y < fbH; y++) {
                    int sy = (y * h) / fbH;
                    const unsigned char *srcRow = rgba + (sy * w * 4);
                    for (int x = 0; x < fbW; x++) {
                        int sx = (x * w) / fbW;
                        const unsigned char *p = srcRow + (sx * 4);
                        /* Xenos tiled framebuffer format: BGRA (b<<24 | g<<16 | r<<8) */
                        uint32_t bgra = ((uint32_t)p[2] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[0] << 8);
                        fb_pset_tiled(fb, fbStride, x, y, bgra);
                    }
                }
                memdcbst(fb, fbBytes);
                stbi_image_free(rgba);
            }
        }

        lwip_close(tcpSock);
        console_init();
        printf("[FX36] Disconnected. Reconnecting...\n");
    }

    return 0;
}
