/*
 * FactorioXboxClient (xenosworks/xsdk -> native Aurora default.xex)
 * Runs directly on Xbox 360 Freeboot / RGH Dashboard (Aurora) with Wi-Fi & LAN!
 *
 * Controls on menu screen:
 *   [X]                     Open Xbox 360 on-screen keyboard to enter Phone IP (auto-saved to fx36.ini)
 *   [LB + RB + BACK + START] Exit to Aurora (also works in-game, or use Xbox Guide -> Home)
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/net.h"
#include "xsdk/present.h"
#include "xsdk/text.h"
#include "xsdk/texture.h"
#include "xsdk/thread.h"
#include "xsdk/xam.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"

#include "../protocol/fx36_protocol.h"

/* Increase XAM socket buffers to max (63 KB) for smooth Wi-Fi/LAN video streaming */
const XsdkNetworkLimits xsdk_network_limits = {
	.stream_sockets   = 8,
	.datagram_sockets = 4,
	.receive_kb       = 63,
	.send_kb          = 32,
};

enum {
	BUFFERS          = 2,
	SWAP_INTERVAL    = 1,
	BEGIN_TIMEOUT_MS = 5000,
};

/* ---- Config ---- */
static pthread_mutex_t g_cfgLock = PTHREAD_MUTEX_INITIALIZER;
static char     g_phoneIp[64] = "192.168.0.100";
static uint16_t g_videoPort   = FX36_VIDEO_PORT;
static uint16_t g_inputPort   = FX36_INPUT_PORT;
static volatile uint32_t g_ipGeneration = 1;

/* ---- Shared State between Video Thread and Main Thread ---- */
static pthread_mutex_t g_frameLock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t       *g_framePixels = NULL;
static uint32_t        g_dispW = 1280;
static uint32_t        g_dispH = 720;
static volatile bool   g_hasFrame = false;
static volatile bool   g_connected = false;
static volatile bool   g_running = true;

static void trim_line(char *s)
{
	size_t len = strlen(s);
	while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
		s[--len] = '\0';
	}
}

static void ascii_to_utf16(const char *src, uint16_t *dst, size_t maxChars)
{
	size_t i = 0;
	while (src[i] && i + 1 < maxChars) {
		dst[i] = (uint16_t)(unsigned char)src[i];
		i++;
	}
	dst[i] = 0;
}

static void utf16_to_ascii(const uint16_t *src, char *dst, size_t maxBytes)
{
	size_t i = 0;
	while (src[i] && i + 1 < maxBytes) {
		uint16_t ch = src[i];
		dst[i] = (ch < 128) ? (char)ch : '?';
		i++;
	}
	dst[i] = '\0';
}

static void load_config(void)
{
	const char *paths[] = { "game:\\fx36.ini", "game:\\..\\xbox360\\fx36.ini", NULL };
	FILE *f = NULL;
	for (int i = 0; paths[i] && !f; i++)
		f = fopen(paths[i], "r");
	if (!f) {
		xsdk_log_write("fx36: fx36.ini not found, using default %s:%u", g_phoneIp, (unsigned)g_videoPort);
		return;
	}
	char line[256];
	while (fgets(line, sizeof line, f)) {
		trim_line(line);
		if (line[0] == '#' || line[0] == ';' || line[0] == '\0')
			continue;
		if (strncmp(line, "ip=", 3) == 0) {
			strncpy(g_phoneIp, line + 3, sizeof(g_phoneIp) - 1);
			g_phoneIp[sizeof(g_phoneIp) - 1] = '\0';
		} else if (strncmp(line, "video_port=", 11) == 0) {
			g_videoPort = (uint16_t)atoi(line + 11);
		} else if (strncmp(line, "input_port=", 11) == 0) {
			g_inputPort = (uint16_t)atoi(line + 11);
		}
	}
	fclose(f);
	xsdk_log_write("fx36: loaded config -> %s:%u (udp %u)", g_phoneIp, (unsigned)g_videoPort, (unsigned)g_inputPort);
}

static void save_config(const char *ip)
{
	FILE *f = fopen("game:\\fx36.ini", "w");
	if (!f) {
		xsdk_log_write("fx36: failed to save game:\\fx36.ini");
		return;
	}
	fprintf(f, "# Factorio Xbox 360 Stream Config\n");
	fprintf(f, "ip=%s\n", ip);
	fprintf(f, "video_port=%u\n", (unsigned)g_videoPort);
	fprintf(f, "input_port=%u\n", (unsigned)g_inputPort);
	fclose(f);
	xsdk_log_write("fx36: saved phone IP %s to game:\\fx36.ini", ip);
}

static bool recv_exact(int sock, void *buf, size_t len, uint32_t myGen)
{
	unsigned char *p = (unsigned char *)buf;
	size_t total = 0;
	while (total < len && g_running && g_ipGeneration == myGen) {
		ssize_t r = recv(sock, p + total, len - total, 0);
		if (r <= 0)
			return false;
		total += (size_t)r;
	}
	return total == len;
}

/* ---- Background Thread (HW Thread 2): TCP MJPEG Receive + Decode + Scale ---- */
static uint32_t video_thread_main(void *ctx)
{
	(void)ctx;
	unsigned char *jpegBuf = (unsigned char *)malloc(FX36_MAX_FRAME_BYTES);
	uint32_t *scratchPixels = (uint32_t *)malloc((size_t)g_dispW * g_dispH * sizeof(uint32_t));
	if (!jpegBuf || !scratchPixels) {
		xsdk_log_write("fx36: video thread out of memory");
		free(jpegBuf);
		free(scratchPixels);
		return 1;
	}

	while (g_running) {
		char targetIp[64];
		uint32_t myGen;
		pthread_mutex_lock(&g_cfgLock);
		strncpy(targetIp, g_phoneIp, sizeof(targetIp) - 1);
		targetIp[sizeof(targetIp) - 1] = '\0';
		myGen = g_ipGeneration;
		pthread_mutex_unlock(&g_cfgLock);

		int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (sock < 0) {
			xsdk_thread_sleep(1000);
			continue;
		}

		int nodelay = 1;
		setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof nodelay);

		struct sockaddr_in addr;
		memset(&addr, 0, sizeof addr);
		addr.sin_family = AF_INET;
		addr.sin_port = htons(g_videoPort);
		if (inet_pton(AF_INET, targetIp, &addr.sin_addr) != 1) {
			close(sock);
			g_connected = false;
			xsdk_thread_sleep(1000);
			continue;
		}

		if (connect(sock, (struct sockaddr *)&addr, sizeof addr) != 0) {
			close(sock);
			g_connected = false;
			xsdk_thread_sleep(1000);
			continue;
		}

		g_connected = true;
		xsdk_log_write("fx36: connected to %s:%u", targetIp, (unsigned)g_videoPort);

		while (g_running && g_ipGeneration == myGen) {
			FX36_VideoHeader hdr;
			if (!recv_exact(sock, &hdr, sizeof hdr, myGen))
				break;

			uint32_t magic = ntohl(hdr.magic);
			uint32_t size  = ntohl(hdr.payloadSize);
			if (magic != FX36_MAGIC_VIDEO || size == 0 || size > FX36_MAX_FRAME_BYTES)
				break;

			if (!recv_exact(sock, jpegBuf, size, myGen))
				break;

			int w = 0, h = 0, comp = 0;
			unsigned char *rgba = stbi_load_from_memory(jpegBuf, (int)size, &w, &h, &comp, 4);
			if (rgba && w > 0 && h > 0) {
				const uint32_t dw = g_dispW;
				const uint32_t dh = g_dispH;
				for (uint32_t y = 0; y < dh; y++) {
					int sy = (int)((y * (uint32_t)h) / dh);
					const unsigned char *srcRow = rgba + ((size_t)sy * (size_t)w * 4);
					uint32_t *dstRow = scratchPixels + ((size_t)y * dw);
					for (uint32_t x = 0; x < dw; x++) {
						int sx = (int)((x * (uint32_t)w) / dw);
						const unsigned char *p = srcRow + ((size_t)sx * 4);
						/* xsdk front buffer holds bytes B, G, R, A -> big-endian word 0xBBGGRRAA */
						dstRow[x] = ((uint32_t)p[2] << 24) | ((uint32_t)p[1] << 16) |
						            ((uint32_t)p[0] << 8) | 0xFFU;
					}
				}
				stbi_image_free(rgba);

				pthread_mutex_lock(&g_frameLock);
				memcpy(g_framePixels, scratchPixels, (size_t)dw * dh * sizeof(uint32_t));
				g_hasFrame = true;
				pthread_mutex_unlock(&g_frameLock);
			}
		}

		g_connected = false;
		g_hasFrame = false;
		close(sock);
		xsdk_log_write("fx36: disconnected, retrying...");
		xsdk_thread_sleep(400);
	}

	free(jpegBuf);
	free(scratchPixels);
	return 0;
}

int main(void)
{
	load_config();

	NTSTATUS status = xsdk_gpu_open();
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("fx36: xsdk_gpu_open failed: 0x%08X", (unsigned)status);
		return 1;
	}

	uint32_t width = 0, height = 0;
	status = xsdk_present_open(XSDK_DISPLAY_720P, BUFFERS, SWAP_INTERVAL, &width, &height);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("fx36: xsdk_present_open failed: 0x%08X", (unsigned)status);
		xsdk_gpu_close();
		return 1;
	}

	g_dispW = width;
	g_dispH = height;
	g_framePixels = (uint32_t *)calloc((size_t)width * height, sizeof(uint32_t));
	if (!g_framePixels) {
		xsdk_present_close();
		xsdk_gpu_close();
		return 1;
	}

	bool textReady = NT_SUCCESS(xsdk_text_open());
	(void)xsdk_system_ui_open(); /* register XAM notification listener for Guide/Keyboard */

	/* Query Xbox 360 own IP for display on menu */
	char xboxIpStr[32] = "...";
	struct in_addr myAddr;
	if (xsdk_net_address(&myAddr) == 0) {
		inet_ntop(AF_INET, &myAddr, xboxIpStr, sizeof xboxIpStr);
	}

	/* Setup non-blocking UDP socket for 60 Hz gamepad input + rumble feedback */
	int udpSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (udpSock >= 0) {
		int flags = fcntl(udpSock, F_GETFL, 0);
		if (flags >= 0)
			fcntl(udpSock, F_SETFL, flags | O_NONBLOCK);
	}

	struct sockaddr_in phoneInputAddr;
	memset(&phoneInputAddr, 0, sizeof phoneInputAddr);
	phoneInputAddr.sin_family = AF_INET;
	phoneInputAddr.sin_port = htons(g_inputPort);
	inet_pton(AF_INET, g_phoneIp, &phoneInputAddr.sin_addr);

	/* Launch TCP video + JPEG decode thread on hardware thread 2 */
	HANDLE videoThread = 0;
	xsdk_thread_create_on(&videoThread, 131072, video_thread_main, NULL, 2);

	/* On-screen keyboard state */
	bool kbdOpen = false;
	XAM_OVERLAPPED kbdOv;
	uint16_t kbdTitle[64], kbdDesc[128], kbdDefault[64], kbdResult[64];
	uint16_t prevButtons = 0;
	uint32_t inputSeq = 0;
	uint32_t animFrame = 0;

	while (g_running) {
		animFrame++;
		bool uiOpen = xsdk_system_ui_open();

		/* Check if on-screen keyboard finished */
		if (kbdOpen) {
			uint32_t kr = xsdk_xam_wait(&kbdOv, 0, NULL);
			if (kr != ERROR_IO_INCOMPLETE) {
				kbdOpen = false;
				if (kr == ERROR_SUCCESS) {
					char newIp[64];
					utf16_to_ascii(kbdResult, newIp, sizeof newIp);
					trim_line(newIp);
					struct in_addr testAddr;
					if (inet_pton(AF_INET, newIp, &testAddr) == 1) {
						pthread_mutex_lock(&g_cfgLock);
						strncpy(g_phoneIp, newIp, sizeof(g_phoneIp) - 1);
						g_phoneIp[sizeof(g_phoneIp) - 1] = '\0';
						g_ipGeneration++;
						pthread_mutex_unlock(&g_cfgLock);
						phoneInputAddr.sin_addr = testAddr;
						save_config(newIp);
					}
				}
			}
		}

		/* 1. Read Controller 0 */
		INPUT_STATE input = { 0 };
		if (!uiOpen && XamInputGetState(0, 0, &input) == ERROR_SUCCESS) {
			uint16_t btns = input.gamepad.buttons;
			uint16_t pressed = (uint16_t)(btns & ~prevButtons);
			prevButtons = btns;

			const uint16_t exitMask = INPUT_GAMEPAD_LEFT_SHOULDER | INPUT_GAMEPAD_RIGHT_SHOULDER |
			                          INPUT_GAMEPAD_BACK | INPUT_GAMEPAD_START;
			if ((btns & exitMask) == exitMask) {
				g_running = false;
				break;
			}

			/* On menu screen (not connected): [X] opens keyboard to edit Phone IP, [B] exits */
			if (!g_connected && !kbdOpen) {
				if (pressed & INPUT_GAMEPAD_X) {
					ascii_to_utf16("Phone IP Address", kbdTitle, 64);
					ascii_to_utf16("Enter your phone Wi-Fi IP (e.g. 192.168.0.105):", kbdDesc, 128);
					pthread_mutex_lock(&g_cfgLock);
					ascii_to_utf16(g_phoneIp, kbdDefault, 64);
					pthread_mutex_unlock(&g_cfgLock);
					memset(kbdResult, 0, sizeof kbdResult);
					xsdk_xam_prepare(&kbdOv);
					uint32_t r = xsdk_xam_keyboard(0, kbdTitle, kbdDesc, kbdDefault, kbdResult, 64, &kbdOv);
					if (r == ERROR_IO_PENDING)
						kbdOpen = true;
				}
			}

			/* Send gamepad state to phone when connected */
			if (g_connected && udpSock >= 0) {
				FX36_InputPacket pkt;
				pkt.magic        = htonl(FX36_MAGIC_INPUT);
				pkt.seq          = htonl(++inputSeq);
				pkt.buttons      = htons(btns);
				pkt.leftTrigger  = input.gamepad.left_trigger;
				pkt.rightTrigger = input.gamepad.right_trigger;
				pkt.thumbLX      = (int16_t)htons((uint16_t)input.gamepad.thumb_lx);
				pkt.thumbLY      = (int16_t)htons((uint16_t)input.gamepad.thumb_ly);
				pkt.thumbRX      = (int16_t)htons((uint16_t)input.gamepad.thumb_rx);
				pkt.thumbRY      = (int16_t)htons((uint16_t)input.gamepad.thumb_ry);
				pkt.reserved     = 0;
				sendto(udpSock, &pkt, sizeof pkt, 0, (struct sockaddr *)&phoneInputAddr, sizeof phoneInputAddr);
			}
		}

		/* 2. Receive Rumble Feedback over UDP */
		if (udpSock >= 0) {
			FX36_RumblePacket rmb;
			ssize_t rcv = recvfrom(udpSock, &rmb, sizeof rmb, 0, NULL, NULL);
			if (rcv == (ssize_t)sizeof rmb && ntohl(rmb.magic) == FX36_MAGIC_RUMBLE) {
				INPUT_VIBRATION vib = { ntohs(rmb.leftMotor), ntohs(rmb.rightMotor) };
				XamInputSetState(0, 0, &vib);
			}
		}

		/* 3. Present Latest Frame or Interactive Menu */
		uint32_t address = 0;
		if (!NT_SUCCESS(xsdk_present_begin(&address, BEGIN_TIMEOUT_MS)))
			break;

		if (g_connected && g_hasFrame) {
			XsdkTexture frameTex;
			if (NT_SUCCESS(xsdk_texture_init(&frameTex, XSDK_FORMAT_A8R8G8B8, width, height, 1, true))) {
				xsdk_texture_attach(&frameTex, xsdk_present_pixels(address));
				pthread_mutex_lock(&g_frameLock);
				xsdk_texture_upload(&frameTex, 0, g_framePixels, width * 4);
				pthread_mutex_unlock(&g_frameLock);
			}
		} else {
			xsdk_gpu_set_target(width, height);
			if (textReady) {
				const char *dots[] = { ".", "..", "...", "...." };
				const char *d = dots[(animFrame / 20) & 3];
				char curIp[64];
				pthread_mutex_lock(&g_cfgLock);
				strncpy(curIp, g_phoneIp, sizeof(curIp) - 1);
				curIp[sizeof(curIp) - 1] = '\0';
				pthread_mutex_unlock(&g_cfgLock);

				char info[384];
				snprintf(info, sizeof info,
					"Display  : %ux%u\n"
					"Xbox IP  : %s\n"
					"Phone IP : %s:%u\n"
					"Status   : Connecting%s",
					(unsigned)width, (unsigned)height,
					xboxIpStr, curIp, (unsigned)g_videoPort, d);

				uint32_t sc = (width >= 1100) ? 2 : 1;
				uint32_t titleSc = (width >= 1100) ? 3 : 2;
				int32_t mx = (int32_t)(width / 12);
				int32_t lh = (int32_t)(XSDK_TEXT_CELL_HEIGHT * sc);

				xsdk_text_draw(mx, (int32_t)(height * 10 / 100), titleSc, 0xFFFF9922, "FACTORIO XBOX 360");
				xsdk_text_draw(mx, (int32_t)(height * 24 / 100), sc, 0xFFFFFFFF, info);
				xsdk_text_draw(mx, (int32_t)(height * 24 / 100) + lh * 5, sc, 0xFF66EE88, "[X] Change Phone IP");
				xsdk_text_draw(mx, (int32_t)(height * 24 / 100) + lh * 7, sc, 0xFFCCCCCC, "[LB+RB+BACK+START] Exit");
				xsdk_text_draw(mx, (int32_t)(height * 24 / 100) + lh * 9, sc, 0xFF888888, "Open Factorio on phone");
			}
			xsdk_gpu_resolve(address, width, height, 0xFF161310);
		}

		xsdk_present_end();
	}

	/* Clean shutdown -> returns cleanly to Aurora */
	INPUT_VIBRATION stopVib = { 0, 0 };
	XamInputSetState(0, 0, &stopVib);

	if (udpSock >= 0)
		close(udpSock);
	if (textReady)
		xsdk_text_close();
	xsdk_present_close();
	xsdk_gpu_close();
	free(g_framePixels);
	return 0;
}
