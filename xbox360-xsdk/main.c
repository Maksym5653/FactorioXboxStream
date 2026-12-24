/*
 * FactorioXboxClient v3 (xenosworks/xsdk -> native Aurora default.xex)
 * Full 720p (1280x720) with 3-Core Parallel JPEG Strip Decoding!
 *
 * Thread placement across Xbox 360's 3 physical PowerPC cores (6 HW threads):
 *   HW 0 (Core 0): Main loop — 60 Hz XInput + UDP + GPU present
 *   HW 1 (Core 0): TCP receiver + Strip 0 JPEG decode
 *   HW 2 (Core 1): Strip 1 JPEG decode worker (dedicated core)
 *   HW 5 (Core 2): Strip 2 JPEG decode worker (dedicated core)
 *   HW 4 (Core 2): 48 kHz Stereo Audio (xsdk_audio_*)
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

#include "xsdk/audio.h"
#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/net.h"
#include "xsdk/present.h"
#include "xsdk/text.h"
#include "xsdk/texture.h"
#include "xsdk/thread.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"

#include "../protocol/fx36_protocol.h"

/* Max XAM socket buffers (63 KB) for smooth 720p Wi-Fi/LAN video + audio */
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
	AUDIO_RING_SLOTS = 32,
	AUDIO_RING_MASK  = AUDIO_RING_SLOTS - 1,
	MAX_STRIP_BYTES  = 512 * 1024,
};

/* ---- Config ---- */
static pthread_mutex_t g_cfgLock = PTHREAD_MUTEX_INITIALIZER;
static char     g_phoneIp[64] = "192.168.0.100";
static uint16_t g_videoPort   = FX36_VIDEO_PORT;
static uint16_t g_inputPort   = FX36_INPUT_PORT;
static volatile uint32_t g_ipGeneration = 1;

/* ---- Zero-Memcpy Double-Buffered Video ---- */
static pthread_mutex_t g_frameLock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t       *g_frameBuf[2] = { NULL, NULL };
static volatile int    g_frontIdx  = 0;
static volatile bool   g_hasFrame  = false;
static volatile bool   g_connected = false;
static volatile bool   g_running   = true;
static uint32_t        g_dispW     = 1280;
static uint32_t        g_dispH     = 720;

/* ---- 3-Core Parallel Strip Decode Job State ---- */
static pthread_mutex_t g_stripLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_stripStartCond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_stripDoneCond  = PTHREAD_COND_INITIALIZER;
static unsigned char  *g_stripJpeg[FX36_VIDEO_STRIPS] = { NULL, NULL, NULL };
static uint32_t        g_stripLen[FX36_VIDEO_STRIPS]  = { 0, 0, 0 };
static uint32_t       *g_jobTargetBuf = NULL;
static uint32_t        g_jobGen       = 0;
static int             g_workersDone  = 0;

/* ---- Audio Ring Buffer (256 stereo int16 samples per slot) ---- */
static int16_t           g_audioRing[AUDIO_RING_SLOTS][FX36_AUDIO_SAMPLES * 2];
static volatile uint32_t g_audioWrite = 0;
static volatile uint32_t g_audioRead  = 0;

static void trim_line(char *s)
{
	size_t len = strlen(s);
	while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
		s[--len] = '\0';
	}
}

static void parse_ip_octets(const char *ip, int oct[4])
{
	int a = 192, b = 168, c = 0, d = 100;
	if (sscanf(ip, "%d.%d.%d.%d", &a, &b, &c, &d) == 4) {
		oct[0] = (a < 0) ? 0 : (a > 255 ? 255 : a);
		oct[1] = (b < 0) ? 0 : (b > 255 ? 255 : b);
		oct[2] = (c < 0) ? 0 : (c > 255 ? 255 : c);
		oct[3] = (d < 0) ? 0 : (d > 255 ? 255 : d);
	}
}

static void load_config(void)
{
	const char *paths[] = { "game:\\fx36.ini", "game:\\..\\xbox360\\fx36.ini", NULL };
	FILE *f = NULL;
	for (int i = 0; paths[i] && !f; i++)
		f = fopen(paths[i], "r");
	if (!f)
		return;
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
}

static void save_config(const char *ip)
{
	FILE *f = fopen("game:\\fx36.ini", "w");
	if (!f)
		return;
	fprintf(f, "# Factorio Xbox 360 Stream Config\n");
	fprintf(f, "ip=%s\n", ip);
	fprintf(f, "video_port=%u\n", (unsigned)g_videoPort);
	fprintf(f, "input_port=%u\n", (unsigned)g_inputPort);
	fclose(f);
}

/* ---- Decode one horizontal strip directly into target display rows ---- */
static void decode_strip_into(int stripIdx, const unsigned char *jpeg, uint32_t len, uint32_t *dstBuf)
{
	if (!jpeg || len == 0 || !dstBuf)
		return;

	int w = 0, h = 0, comp = 0;
	unsigned char *rgb = stbi_load_from_memory(jpeg, (int)len, &w, &h, &comp, 3);
	if (!rgb || w <= 0 || h <= 0) {
		if (rgb) stbi_image_free(rgb);
		return;
	}

	const uint32_t dw = g_dispW;
	const uint32_t dh = g_dispH;
	/* If Xbox is in 4:3 kernel mode (640x480), letterbox 16:9 cleanly into 640x360 so picture isn't squashed! */
	uint32_t activeH = dh;
	uint32_t yOffset = 0;
	if (dw * 3 == dh * 4) {
		activeH = (dw * 9) / 16;
		yOffset = (dh - activeH) / 2;
	}
	const uint32_t yStart = yOffset + (activeH * (uint32_t)stripIdx) / FX36_VIDEO_STRIPS;
	const uint32_t yEnd   = yOffset + (activeH * (uint32_t)(stripIdx + 1)) / FX36_VIDEO_STRIPS;
	const uint32_t dstH   = yEnd - yStart;
	const uint32_t srcStride = (uint32_t)w * 3;

	if ((uint32_t)w == dw && (uint32_t)h == dstH) {
		/* Ultra-fast 1:1 path */
		const unsigned char *s = rgb;
		uint32_t *d = dstBuf + yStart * dw;
		const uint32_t count = dw * dstH;
		for (uint32_t i = 0; i < count; i++) {
			d[i] = ((uint32_t)s[2] << 24) | ((uint32_t)s[1] << 16) |
			       ((uint32_t)s[0] << 8) | 0xFFU;
			s += 3;
		}
	} else {
		/* Smooth 2-tap horizontally filtered scaling (far crisper text than nearest-neighbor!) */
		uint32_t sx0Lut[1280];
		uint32_t sx1Lut[1280];
		uint32_t fracLut[1280];
		const uint32_t maxW = (dw <= 1280) ? dw : 1280;
		const uint32_t stepX = ((uint32_t)(w - 1) << 16) / (maxW > 1 ? (maxW - 1) : 1);
		uint32_t accX = 0;
		for (uint32_t x = 0; x < maxW; x++) {
			uint32_t ix = accX >> 16;
			uint32_t fx = (accX >> 8) & 0xFF;
			uint32_t ix1 = (ix + 1 < (uint32_t)w) ? (ix + 1) : ix;
			sx0Lut[x] = ix * 3;
			sx1Lut[x] = ix1 * 3;
			fracLut[x] = fx;
			accX += stepX;
		}

		for (uint32_t dy = 0; dy < dstH; dy++) {
			const unsigned char *srcRow = rgb + ((dy * (uint32_t)h) / dstH) * srcStride;
			uint32_t *d = dstBuf + (yStart + dy) * dw;
			for (uint32_t x = 0; x < maxW; x++) {
				const unsigned char *p0 = srcRow + sx0Lut[x];
				const unsigned char *p1 = srcRow + sx1Lut[x];
				uint32_t f = fracLut[x];
				uint32_t inv = 256 - f;
				uint32_t r = (p0[0] * inv + p1[0] * f) >> 8;
				uint32_t g = (p0[1] * inv + p1[1] * f) >> 8;
				uint32_t b = (p0[2] * inv + p1[2] * f) >> 8;
				d[x] = (b << 24) | (g << 16) | (r << 8) | 0xFFU;
			}
		}
	}

	stbi_image_free(rgb);
}

/* ---- Strip Decoder Worker Thread (HW Thread 2 & HW Thread 5) ---- */
static uint32_t strip_worker_main(void *ctx)
{
	int myStrip = (int)(intptr_t)ctx;
	uint32_t lastGen = 0;

	while (g_running) {
		pthread_mutex_lock(&g_stripLock);
		while (g_running && g_jobGen == lastGen)
			pthread_cond_wait(&g_stripStartCond, &g_stripLock);
		if (!g_running) {
			pthread_mutex_unlock(&g_stripLock);
			break;
		}
		lastGen = g_jobGen;
		const unsigned char *jpeg = g_stripJpeg[myStrip];
		uint32_t len = g_stripLen[myStrip];
		uint32_t *dst = g_jobTargetBuf;
		pthread_mutex_unlock(&g_stripLock);

		decode_strip_into(myStrip, jpeg, len, dst);

		pthread_mutex_lock(&g_stripLock);
		g_workersDone++;
		if (g_workersDone >= FX36_VIDEO_STRIPS - 1)
			pthread_cond_signal(&g_stripDoneCond);
		pthread_mutex_unlock(&g_stripLock);
	}
	return 0;
}

/* ---- Background Thread (HW Thread 4): 48 kHz Stereo Audio Output ---- */
static uint32_t audio_thread_main(void *ctx)
{
	(void)ctx;
	if (!NT_SUCCESS(xsdk_audio_open(XSDK_AUDIO_FRAMES_AHEAD_DEFAULT)))
		return 1;

	const float inv32768 = 1.0f / 32768.0f;

	while (g_running) {
		float *out = NULL;
		NTSTATUS st = xsdk_audio_next_frame(50, &out);
		if (!NT_SUCCESS(st) || !out)
			continue;

		uint32_t rd = g_audioRead;
		uint32_t wr = g_audioWrite;
		if (wr != rd && g_connected) {
			if (wr - rd > 12) {
				rd = wr - 4;
				g_audioRead = rd;
			}
			const int16_t *pcm = g_audioRing[rd & AUDIO_RING_MASK];
			float *fl = out + XSDK_AUDIO_FRONT_LEFT * XSDK_AUDIO_FRAME_SAMPLES;
			float *fr = out + XSDK_AUDIO_FRONT_RIGHT * XSDK_AUDIO_FRAME_SAMPLES;
			for (uint32_t i = 0; i < XSDK_AUDIO_FRAME_SAMPLES; i++) {
				fl[i] = (float)pcm[i * 2] * inv32768;
				fr[i] = (float)pcm[i * 2 + 1] * inv32768;
			}
			memset(out + 2 * XSDK_AUDIO_FRAME_SAMPLES, 0,
				4 * XSDK_AUDIO_FRAME_SAMPLES * sizeof(float));
			__asm__ volatile("lwsync" ::: "memory");
			g_audioRead = rd + 1;
		} else {
			memset(out, 0, XSDK_AUDIO_FRAME_FLOATS * sizeof(float));
		}

		xsdk_audio_queue_frame();
	}

	xsdk_audio_close();
	return 0;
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

/* ---- Background Thread (HW Thread 1): TCP Receiver + Strip 0 Decoder ---- */
static uint32_t video_thread_main(void *ctx)
{
	(void)ctx;
	int backIdx = 1;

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
		if (inet_pton(AF_INET, targetIp, &addr.sin_addr) != 1 ||
		    connect(sock, (struct sockaddr *)&addr, sizeof addr) != 0) {
			close(sock);
			g_connected = false;
			xsdk_thread_sleep(1000);
			continue;
		}

		g_connected = true;

		while (g_running && g_ipGeneration == myGen) {
			uint32_t rawMagic = 0;
			if (!recv_exact(sock, &rawMagic, 4, myGen))
				break;

			uint32_t magic = ntohl(rawMagic);
			if (magic == FX36_MAGIC_VIDEO3) {
				/* 3-strip 720p parallel frame (16 remaining header bytes: w, h, s0, s1, s2) */
				unsigned char rest[16];
				if (!recv_exact(sock, rest, sizeof rest, myGen))
					break;
				bool sizesOk = true;
				for (int s = 0; s < FX36_VIDEO_STRIPS; s++) {
					uint32_t szNet = 0;
					memcpy(&szNet, rest + 4 + s * 4, 4);
					g_stripLen[s] = ntohl(szNet);
					if (g_stripLen[s] == 0 || g_stripLen[s] > MAX_STRIP_BYTES) {
						sizesOk = false;
						break;
					}
				}
				if (!sizesOk)
					break;

				bool rxOk = true;
				for (int s = 0; s < FX36_VIDEO_STRIPS; s++) {
					if (!recv_exact(sock, g_stripJpeg[s], g_stripLen[s], myGen)) {
						rxOk = false;
						break;
					}
				}
				if (!rxOk)
					break;

				/* Dispatch Strips 1 & 2 to Core 1 & Core 2, decode Strip 0 here on Core 0! */
				pthread_mutex_lock(&g_stripLock);
				g_jobTargetBuf = g_frameBuf[backIdx];
				g_workersDone = 0;
				g_jobGen++;
				pthread_cond_broadcast(&g_stripStartCond);
				pthread_mutex_unlock(&g_stripLock);

				decode_strip_into(0, g_stripJpeg[0], g_stripLen[0], g_frameBuf[backIdx]);

				pthread_mutex_lock(&g_stripLock);
				while (g_running && g_workersDone < FX36_VIDEO_STRIPS - 1)
					pthread_cond_wait(&g_stripDoneCond, &g_stripLock);
				pthread_mutex_unlock(&g_stripLock);
			} else if (magic == FX36_MAGIC_VIDEO) {
				/* Backwards-compatible single-JPEG frame (8 remaining header bytes: w, h, size) */
				unsigned char rest[8];
				if (!recv_exact(sock, rest, sizeof rest, myGen))
					break;
				uint32_t szNet = 0;
				memcpy(&szNet, rest + 4, 4);
				uint32_t sz = ntohl(szNet);
				if (sz == 0 || sz > MAX_STRIP_BYTES)
					break;
				if (!recv_exact(sock, g_stripJpeg[0], sz, myGen))
					break;

				/* Decode full single frame into g_frameBuf[backIdx] */
				int w = 0, h = 0, comp = 0;
				unsigned char *rgb = stbi_load_from_memory(g_stripJpeg[0], (int)sz, &w, &h, &comp, 3);
				if (rgb && w > 0 && h > 0) {
					const uint32_t dw = g_dispW;
					const uint32_t dh = g_dispH;
					const uint32_t maxW = (dw <= 1280) ? dw : 1280;
					int sxLut[1280];
					for (uint32_t x = 0; x < maxW; x++)
						sxLut[x] = (int)((x * (uint32_t)w) / dw) * 3;
					uint32_t *dstBuf = g_frameBuf[backIdx];
					const uint32_t srcStride = (uint32_t)w * 3;
					for (uint32_t y = 0; y < dh; y++) {
						const unsigned char *srcRow = rgb + ((y * (uint32_t)h) / dh) * srcStride;
						uint32_t *d = dstBuf + y * dw;
						for (uint32_t x = 0; x < maxW; x++) {
							const unsigned char *p = srcRow + sxLut[x];
							d[x] = ((uint32_t)p[2] << 24) | ((uint32_t)p[1] << 16) |
							       ((uint32_t)p[0] << 8) | 0xFFU;
						}
					}
					stbi_image_free(rgb);
				}
			} else {
				xsdk_log_write("fx36: unexpected magic 0x%08X", (unsigned)magic);
				break;
			}

			/* Zero-memcpy pointer swap! */
			pthread_mutex_lock(&g_frameLock);
			g_frontIdx = backIdx;
			backIdx = 1 - backIdx;
			g_hasFrame = true;
			pthread_mutex_unlock(&g_frameLock);
		}

		g_connected = false;
		g_hasFrame = false;
		close(sock);
		xsdk_thread_sleep(400);
	}

	return 0;
}

int main(void)
{
	load_config();

	NTSTATUS status = xsdk_gpu_open();
	if (!NT_SUCCESS(status))
		return 1;

	uint32_t width = 0, height = 0;
	status = xsdk_present_open(XSDK_DISPLAY_720P, BUFFERS, SWAP_INTERVAL, &width, &height);
	if (!NT_SUCCESS(status)) {
		xsdk_gpu_close();
		return 1;
	}

	g_dispW = width;
	g_dispH = height;
	g_frameBuf[0] = (uint32_t *)calloc((size_t)width * height, sizeof(uint32_t));
	g_frameBuf[1] = (uint32_t *)calloc((size_t)width * height, sizeof(uint32_t));
	for (int s = 0; s < FX36_VIDEO_STRIPS; s++)
		g_stripJpeg[s] = (unsigned char *)malloc(MAX_STRIP_BYTES);

	if (!g_frameBuf[0] || !g_frameBuf[1] || !g_stripJpeg[0] || !g_stripJpeg[1] || !g_stripJpeg[2]) {
		xsdk_present_close();
		xsdk_gpu_close();
		return 1;
	}

	bool textReady = NT_SUCCESS(xsdk_text_open());

	char xboxIpStr[32] = "...";
	struct in_addr myAddr;
	if (xsdk_net_address(&myAddr) == 0) {
		inet_ntop(AF_INET, &myAddr, xboxIpStr, sizeof xboxIpStr);
		if (strcmp(g_phoneIp, "192.168.0.100") == 0) {
			int xb[4] = { 192, 168, 0, 1 };
			parse_ip_octets(xboxIpStr, xb);
			snprintf(g_phoneIp, sizeof g_phoneIp, "%d.%d.%d.100", xb[0], xb[1], xb[2]);
		}
	}

	int editOct[4] = { 192, 168, 0, 100 };
	parse_ip_octets(g_phoneIp, editOct);
	int selOct = 3;
	bool savedFlash = false;
	uint32_t savedTimer = 0;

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

	/* Launch 3-core parallel video workers + audio thread */
	HANDLE worker1 = 0, worker2 = 0, videoThread = 0, audioThread = 0;
	xsdk_thread_create_on(&worker1, 131072, strip_worker_main, (void *)(intptr_t)1, 2);
	xsdk_thread_create_on(&worker2, 131072, strip_worker_main, (void *)(intptr_t)2, 5);
	xsdk_thread_create_on(&videoThread, 131072, video_thread_main, NULL, 1);
	xsdk_thread_create_on(&audioThread, 65536, audio_thread_main, NULL, 4);

	uint16_t prevButtons = 0;
	uint32_t holdTimer = 0;
	uint32_t inputSeq = 0;
	uint32_t animFrame = 0;
	unsigned char udpRxBuf[1500];

	while (g_running) {
		animFrame++;
		if (savedTimer > 0 && --savedTimer == 0)
			savedFlash = false;

		INPUT_STATE input = { 0 };
		if (XamInputGetState(0, 0, &input) == ERROR_SUCCESS) {
			uint16_t btns = input.gamepad.buttons;
			uint16_t pressed = (uint16_t)(btns & ~prevButtons);
			prevButtons = btns;

			const uint16_t exitMask = INPUT_GAMEPAD_LEFT_SHOULDER | INPUT_GAMEPAD_RIGHT_SHOULDER |
			                          INPUT_GAMEPAD_BACK | INPUT_GAMEPAD_START;
			if ((btns & exitMask) == exitMask) {
				g_running = false;
				break;
			}

			if (!g_connected) {
				if (pressed & INPUT_GAMEPAD_B) {
					g_running = false;
					break;
				}
				if (pressed & INPUT_GAMEPAD_DPAD_LEFT)  selOct = (selOct + 3) & 3;
				if (pressed & INPUT_GAMEPAD_DPAD_RIGHT) selOct = (selOct + 1) & 3;

				bool stepUp   = (pressed & INPUT_GAMEPAD_DPAD_UP) != 0;
				bool stepDown = (pressed & INPUT_GAMEPAD_DPAD_DOWN) != 0;
				if (btns & (INPUT_GAMEPAD_DPAD_UP | INPUT_GAMEPAD_DPAD_DOWN)) {
					holdTimer++;
					if (holdTimer > 18 && (holdTimer % 3) == 0) {
						if (btns & INPUT_GAMEPAD_DPAD_UP)   stepUp = true;
						if (btns & INPUT_GAMEPAD_DPAD_DOWN) stepDown = true;
					}
				} else {
					holdTimer = 0;
				}

				if (stepUp)   editOct[selOct] = (editOct[selOct] + 1) & 255;
				if (stepDown) editOct[selOct] = (editOct[selOct] + 255) & 255;
				if (pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) editOct[selOct] = (editOct[selOct] + 10) & 255;
				if (pressed & INPUT_GAMEPAD_LEFT_SHOULDER)  editOct[selOct] = (editOct[selOct] + 246) & 255;

				if (pressed & INPUT_GAMEPAD_A) {
					char newIp[64];
					snprintf(newIp, sizeof newIp, "%d.%d.%d.%d",
						editOct[0], editOct[1], editOct[2], editOct[3]);
					pthread_mutex_lock(&g_cfgLock);
					strncpy(g_phoneIp, newIp, sizeof(g_phoneIp) - 1);
					g_phoneIp[sizeof(g_phoneIp) - 1] = '\0';
					g_ipGeneration++;
					pthread_mutex_unlock(&g_cfgLock);
					inet_pton(AF_INET, newIp, &phoneInputAddr.sin_addr);
					save_config(newIp);
					savedFlash = true;
					savedTimer = 120;
				}
			} else if (udpSock >= 0) {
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

		/* Drain pending UDP packets (Audio + Rumble) */
		if (udpSock >= 0) {
			for (int n = 0; n < 32; n++) {
				ssize_t rcv = recvfrom(udpSock, udpRxBuf, sizeof udpRxBuf, 0, NULL, NULL);
				if (rcv < 8)
					break;

				uint32_t magic;
				memcpy(&magic, udpRxBuf, 4);
				magic = ntohl(magic);

				if (magic == FX36_MAGIC_AUDIO && rcv >= (ssize_t)(8 + FX36_AUDIO_SAMPLES * 4)) {
					uint32_t wr = g_audioWrite;
					if (wr - g_audioRead < AUDIO_RING_SLOTS) {
						memcpy(g_audioRing[wr & AUDIO_RING_MASK], udpRxBuf + 8, FX36_AUDIO_SAMPLES * 4);
						__asm__ volatile("lwsync" ::: "memory");
						g_audioWrite = wr + 1;
					}
				} else if (magic == FX36_MAGIC_RUMBLE && rcv >= (ssize_t)sizeof(FX36_RumblePacket)) {
					FX36_RumblePacket rmb;
					memcpy(&rmb, udpRxBuf, sizeof rmb);
					INPUT_VIBRATION vib = { ntohs(rmb.leftMotor), ntohs(rmb.rightMotor) };
					XamInputSetState(0, 0, &vib);
				}
			}
		}

		/* Present Latest Frame or Built-In Menu */
		uint32_t address = 0;
		if (!NT_SUCCESS(xsdk_present_begin(&address, BEGIN_TIMEOUT_MS)))
			break;

		if (g_connected && g_hasFrame) {
			XsdkTexture frameTex;
			if (NT_SUCCESS(xsdk_texture_init(&frameTex, XSDK_FORMAT_A8R8G8B8, width, height, 1, true))) {
				xsdk_texture_attach(&frameTex, xsdk_present_pixels(address));
				pthread_mutex_lock(&g_frameLock);
				const uint32_t *src = g_frameBuf[g_frontIdx];
				xsdk_texture_upload(&frameTex, 0, src, width * 4);
				pthread_mutex_unlock(&g_frameLock);
			}
		} else {
			xsdk_gpu_set_target(width, height);
			if (textReady) {
				const char *dots[] = { ".", "..", "...", "...." };
				const char *d = dots[(animFrame / 20) & 3];

				uint32_t sc = (width >= 1100) ? 2 : 1;
				uint32_t titleSc = (width >= 1100) ? 3 : 2;
				int32_t mx = (int32_t)(width / 12);
				int32_t lh = (int32_t)(XSDK_TEXT_CELL_HEIGHT * sc);
				int32_t y0 = (int32_t)(height * 8 / 100);

				char editLine[96];
				snprintf(editLine, sizeof editLine, "Phone IP: %s%d%s . %s%d%s . %s%d%s . %s%d%s",
					selOct == 0 ? "[" : " ", editOct[0], selOct == 0 ? "]" : " ",
					selOct == 1 ? "[" : " ", editOct[1], selOct == 1 ? "]" : " ",
					selOct == 2 ? "[" : " ", editOct[2], selOct == 2 ? "]" : " ",
					selOct == 3 ? "[" : " ", editOct[3], selOct == 3 ? "]" : " ");

				char infoLine[192];
				snprintf(infoLine, sizeof infoLine,
					"Xbox IP : %s   (%ux%u 3-Core 720p)\n"
					"Status  : %s%s",
					xboxIpStr, (unsigned)width, (unsigned)height,
					savedFlash ? "Saved! Connecting" : "Connecting", d);

				xsdk_text_draw(mx, y0, titleSc, 0xFFFF9922, "FACTORIO XBOX 360 HD");
				xsdk_text_draw(mx, y0 + lh * 3, sc, 0xFFCCCCCC, infoLine);
				xsdk_text_draw(mx, y0 + lh * 6, sc, 0xFF66EEFF, editLine);
				xsdk_text_draw(mx, y0 + lh * 9, sc, 0xFFFFFFFF, "D-Pad L/R: Select   U/D: +/-1");
				xsdk_text_draw(mx, y0 + lh * 10 + 4, sc, 0xFFFFFFFF, "LB / RB  : -10 / +10");
				xsdk_text_draw(mx, y0 + lh * 12, sc, 0xFF66EE88, "[A] Save & Connect");
				xsdk_text_draw(mx, y0 + lh * 13 + 4, sc, 0xFFFF7766, "[B] Exit to Aurora");
			}
			xsdk_gpu_resolve(address, width, height, 0xFF161310);
		}

		xsdk_present_end();
	}

	/* Wake strip workers to exit cleanly */
	pthread_mutex_lock(&g_stripLock);
	pthread_cond_broadcast(&g_stripStartCond);
	pthread_cond_broadcast(&g_stripDoneCond);
	pthread_mutex_unlock(&g_stripLock);

	INPUT_VIBRATION stopVib = { 0, 0 };
	XamInputSetState(0, 0, &stopVib);

	if (udpSock >= 0)
		close(udpSock);
	if (textReady)
		xsdk_text_close();
	xsdk_present_close();
	xsdk_gpu_close();
	free(g_frameBuf[0]);
	free(g_frameBuf[1]);
	for (int s = 0; s < FX36_VIDEO_STRIPS; s++)
		free(g_stripJpeg[s]);
	return 0;
}
