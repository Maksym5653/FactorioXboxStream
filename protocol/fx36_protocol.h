#ifndef FX36_PROTOCOL_H
#define FX36_PROTOCOL_H

/*
 * Factorio Xbox 360 <-> Android (Pocket Foundry) Streaming Protocol (FX36)
 * All multi-byte fields are in Network Byte Order (Big-Endian).
 * Note: Xbox 360 PowerPC (Xenon) is natively Big-Endian; Android (ARM64) is Little-Endian.
 */

#ifdef _XBOX
#include <xtl.h>
typedef unsigned char      fx_u8;
typedef unsigned short     fx_u16;
typedef short              fx_i16;
typedef unsigned int       fx_u32;
#else
#include <stdint.h>
typedef uint8_t            fx_u8;
typedef uint16_t           fx_u16;
typedef int16_t            fx_i16;
typedef uint32_t           fx_u32;
#endif

#define FX36_VIDEO_PORT    36000   /* TCP: Phone (server) -> Xbox 360 (client) */
#define FX36_INPUT_PORT    36001   /* UDP: Xbox 360 <-> Phone (gamepad + rumble) */

#define FX36_MAGIC_VIDEO   0x46583336U /* "FX36" (single JPEG) */
#define FX36_MAGIC_VIDEO3  0x46583337U /* "FX37" (3 parallel JPEG strips for 3-core Xbox 360 decode) */
#define FX36_MAGIC_INPUT   0x494E3336U /* "IN36" */
#define FX36_MAGIC_RUMBLE  0x524D3336U /* "RM36" */
#define FX36_MAGIC_AUDIO   0x41553336U /* "AU36" */

#define FX36_VIDEO_STRIPS  3
#define FX36_AUDIO_SAMPLES 256         /* 256 stereo 48kHz int16 samples per UDP packet (1024 bytes PCM) */

#define FX36_MAX_FRAME_BYTES (2 * 1024 * 1024) /* 2 MB safety limit per JPEG frame */

/* XInput button bitmasks (matches XINPUT_GAMEPAD.wButtons) */
#define FX36_BTN_DPAD_UP        0x0001
#define FX36_BTN_DPAD_DOWN      0x0002
#define FX36_BTN_DPAD_LEFT      0x0004
#define FX36_BTN_DPAD_RIGHT     0x0008
#define FX36_BTN_START          0x0010
#define FX36_BTN_BACK           0x0020
#define FX36_BTN_LEFT_THUMB     0x0040
#define FX36_BTN_RIGHT_THUMB    0x0080
#define FX36_BTN_LEFT_SHOULDER  0x0100
#define FX36_BTN_RIGHT_SHOULDER 0x0200
#define FX36_BTN_A              0x1000
#define FX36_BTN_B              0x2000
#define FX36_BTN_X              0x4000
#define FX36_BTN_Y              0x8000

#pragma pack(push, 1)

/* 12-byte header preceding every single-JPEG frame over TCP */
typedef struct FX36_VideoHeader {
    fx_u32 magic;        /* FX36_MAGIC_VIDEO */
    fx_u16 width;        /* Frame width in pixels */
    fx_u16 height;       /* Frame height in pixels */
    fx_u32 payloadSize;  /* Byte length of JPEG payload */
} FX36_VideoHeader;

/* 20-byte header preceding a 3-strip parallel JPEG frame over TCP ("FX37") */
typedef struct FX36_StripVideoHeader {
    fx_u32 magic;        /* FX36_MAGIC_VIDEO3 */
    fx_u16 width;        /* Full frame width (e.g. 1280) */
    fx_u16 height;       /* Full frame height (e.g. 720) */
    fx_u32 stripSize[FX36_VIDEO_STRIPS]; /* Byte length of each 1280x240 JPEG strip */
} FX36_StripVideoHeader;

/* 24-byte gamepad state packet sent over UDP at ~60 Hz */
typedef struct FX36_InputPacket {
    fx_u32 magic;        /* FX36_MAGIC_INPUT */
    fx_u32 seq;          /* Monotonically increasing sequence number */
    fx_u16 buttons;      /* Bitmask of FX36_BTN_* */
    fx_u8  leftTrigger;  /* 0..255 */
    fx_u8  rightTrigger; /* 0..255 */
    fx_i16 thumbLX;      /* -32768..32767 (Right = +) */
    fx_i16 thumbLY;      /* -32768..32767 (Up = + in XInput) */
    fx_i16 thumbRX;      /* -32768..32767 (Right = +) */
    fx_i16 thumbRY;      /* -32768..32767 (Up = + in XInput) */
    fx_u32 reserved;     /* 0 */
} FX36_InputPacket;

/* 8-byte rumble feedback packet sent over UDP from Phone -> Xbox 360 */
typedef struct FX36_RumblePacket {
    fx_u32 magic;        /* FX36_MAGIC_RUMBLE */
    fx_u16 leftMotor;    /* 0..65535 */
    fx_u16 rightMotor;   /* 0..65535 */
} FX36_RumblePacket;

#pragma pack(pop)

#endif /* FX36_PROTOCOL_H */
