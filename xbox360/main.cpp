/*
 * FactorioXboxClient - Xbox 360 (Freeboot / Aurora) Streaming Client
 * Receives MJPEG video over TCP from Pocket Foundry (Android)
 * Sends Xbox 360 gamepad input over UDP at 60 Hz & receives Rumble feedback
 *
 * Build with: Visual Studio 2010 + Xbox 360 SDK (XDK)
 * Exit combo: LB + RB + BACK + START -> returns to Aurora / Dashboard
 */

#include <xtl.h>
#include <d3d9.h>
#include <d3dx9.h>
#include <winsockx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../protocol/fx36_protocol.h"

/* ---- Configuration ---- */
static char     g_phoneIp[64]   = "192.168.1.100";
static fx_u16   g_videoPort     = FX36_VIDEO_PORT;
static fx_u16   g_inputPort     = FX36_INPUT_PORT;

/* ---- D3D9 Globals ---- */
static IDirect3D9*             g_d3d            = NULL;
static IDirect3DDevice9*       g_device         = NULL;
static IDirect3DVertexShader9* g_vs             = NULL;
static IDirect3DPixelShader9*  g_ps             = NULL;
static IDirect3DVertexDeclaration9* g_vdecl     = NULL;
static IDirect3DTexture9*      g_frameTex       = NULL;
static int                     g_texWidth       = 0;
static int                     g_texHeight      = 0;

/* ---- Shared Video Frame Buffer (double-buffered via critical section) ---- */
static CRITICAL_SECTION g_frameLock;
static unsigned char*   g_jpegReadyBuf  = NULL;
static unsigned int     g_jpegReadySize = 0;
static int              g_jpegReadyW    = 0;
static int              g_jpegReadyH    = 0;
static bool             g_hasNewFrame   = false;
static volatile bool    g_connected     = false;
static volatile bool    g_running       = true;

/* ---- Fullscreen Quad Vertex ---- */
struct QuadVertex {
    float x, y, z, w;
    float u, v;
};

static const QuadVertex g_quadVerts[4] = {
    { -1.0f,  1.0f, 0.0f, 1.0f,  0.0f, 0.0f },
    {  1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 0.0f },
    { -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 1.0f },
    {  1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f },
};

static const char* g_hlslSource =
    "struct VS_IN  { float4 pos : POSITION; float2 uv : TEXCOORD0; };\n"
    "struct VS_OUT { float4 pos : POSITION; float2 uv : TEXCOORD0; };\n"
    "sampler2D frameTex : register(s0);\n"
    "VS_OUT VSMain(VS_IN i) {\n"
    "    VS_OUT o;\n"
    "    o.pos = i.pos;\n"
    "    o.uv  = i.uv;\n"
    "    return o;\n"
    "}\n"
    "float4 PSMain(VS_OUT i) : COLOR {\n"
    "    return tex2D(frameTex, i.uv);\n"
    "}\n";

/* ---- Helpers ---- */
static void TrimLine(char* s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static void LoadConfig() {
    FILE* f = fopen("game:\\fx36.ini", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        TrimLine(line);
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
}

static bool RecvExact(SOCKET s, void* buf, int len) {
    char* p = (char*)buf;
    int total = 0;
    while (total < len && g_running) {
        int r = recv(s, p + total, len - total, 0);
        if (r <= 0) return false;
        total += r;
    }
    return total == len;
}

/* ---- Background Thread: TCP Video Receiver ---- */
static DWORD WINAPI VideoThreadProc(LPVOID) {
    unsigned char* recvBuf = (unsigned char*)malloc(FX36_MAX_FRAME_BYTES);
    if (!recvBuf) return 1;

    while (g_running) {
        SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET) {
            Sleep(1000);
            continue;
        }

        int nodelay = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));

        int rcvTimeout = 4000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeout, sizeof(rcvTimeout));

        sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(g_videoPort);
        addr.sin_addr.s_addr = inet_addr(g_phoneIp);

        if (connect(sock, (sockaddr*)&addr, sizeof(addr)) != 0) {
            closesocket(sock);
            g_connected = false;
            Sleep(1500);
            continue;
        }

        g_connected = true;

        while (g_running) {
            FX36_VideoHeader hdr;
            if (!RecvExact(sock, &hdr, sizeof(hdr))) break;

            fx_u32 magic = ntohl(hdr.magic);
            fx_u16 w     = ntohs(hdr.width);
            fx_u16 h     = ntohs(hdr.height);
            fx_u32 size  = ntohl(hdr.payloadSize);

            if (magic != FX36_MAGIC_VIDEO || size == 0 || size > FX36_MAX_FRAME_BYTES) {
                break;
            }

            if (!RecvExact(sock, recvBuf, (int)size)) break;

            EnterCriticalSection(&g_frameLock);
            memcpy(g_jpegReadyBuf, recvBuf, size);
            g_jpegReadySize = size;
            g_jpegReadyW    = w;
            g_jpegReadyH    = h;
            g_hasNewFrame   = true;
            LeaveCriticalSection(&g_frameLock);
        }

        g_connected = false;
        closesocket(sock);
        Sleep(500);
    }

    free(recvBuf);
    return 0;
}

/* ---- Direct3D 9 Initialization ---- */
static bool InitD3D() {
    g_d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!g_d3d) return false;

    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    pp.BackBufferWidth        = 1280;
    pp.BackBufferHeight       = 720;
    pp.BackBufferFormat       = D3DFMT_A8R8G8B8;
    pp.BackBufferCount        = 1;
    pp.SwapEffect             = D3DSWAPEFFECT_DISCARD;
    pp.PresentationInterval   = D3DPRESENT_INTERVAL_ONE;

    if (FAILED(g_d3d->CreateDevice(0, D3DDEVTYPE_HAL, NULL,
                                   D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &g_device))) {
        return false;
    }

    ID3DXBuffer* vsCode = NULL;
    ID3DXBuffer* psCode = NULL;
    ID3DXBuffer* errBuf = NULL;

    if (FAILED(D3DXCompileShader(g_hlslSource, (UINT)strlen(g_hlslSource), NULL, NULL,
                                 "VSMain", "vs_2_0", 0, &vsCode, &errBuf, NULL))) {
        if (errBuf) errBuf->Release();
        return false;
    }
    g_device->CreateVertexShader((const DWORD*)vsCode->GetBufferPointer(), &g_vs);
    vsCode->Release();

    if (FAILED(D3DXCompileShader(g_hlslSource, (UINT)strlen(g_hlslSource), NULL, NULL,
                                 "PSMain", "ps_2_0", 0, &psCode, &errBuf, NULL))) {
        if (errBuf) errBuf->Release();
        return false;
    }
    g_device->CreatePixelShader((const DWORD*)psCode->GetBufferPointer(), &g_ps);
    psCode->Release();

    static const D3DVERTEXELEMENT9 elems[] = {
        { 0, 0,  D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
        { 0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
        D3DDECL_END()
    };
    g_device->CreateVertexDeclaration(elems, &g_vdecl);

    return true;
}

static void EnsureFrameTexture(int w, int h) {
    if (g_frameTex && g_texWidth == w && g_texHeight == h) return;
    if (g_frameTex) {
        g_device->SetTexture(0, NULL);
        g_frameTex->Release();
        g_frameTex = NULL;
    }
    if (SUCCEEDED(g_device->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_frameTex, NULL))) {
        g_texWidth  = w;
        g_texHeight = h;
    }
}

static bool InitNetwork() {
    XNetStartupParams xnsp;
    memset(&xnsp, 0, sizeof(xnsp));
    xnsp.cfgSizeOfStruct = sizeof(XNetStartupParams);
    /* Critical on Freeboot/RGH: allows standard LAN TCP/UDP without Xbox Live encryption */
    xnsp.cfgFlags = XNET_STARTUP_BYPASS_SECURITY;
    if (XNetStartup(&xnsp) != 0) return false;

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    return true;
}

/* ---- Entry Point ---- */
void __cdecl main() {
    LoadConfig();

    if (!InitD3D()) return;
    if (!InitNetwork()) return;

    InitializeCriticalSection(&g_frameLock);
    g_jpegReadyBuf = (unsigned char*)malloc(FX36_MAX_FRAME_BYTES);
    unsigned char* localJpeg = (unsigned char*)malloc(FX36_MAX_FRAME_BYTES);
    if (!g_jpegReadyBuf || !localJpeg) return;

    /* Start TCP Video Thread */
    HANDLE hVideoThread = CreateThread(NULL, 65536, VideoThreadProc, NULL, 0, NULL);

    /* Setup Non-Blocking UDP Socket for Gamepad + Rumble */
    SOCKET udpSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    u_long nonBlock = 1;
    ioctlsocket(udpSock, FIONBIO, &nonBlock);

    sockaddr_in phoneInputAddr;
    memset(&phoneInputAddr, 0, sizeof(phoneInputAddr));
    phoneInputAddr.sin_family = AF_INET;
    phoneInputAddr.sin_port = htons(g_inputPort);
    phoneInputAddr.sin_addr.s_addr = inet_addr(g_phoneIp);

    fx_u32 inputSeq = 0;

    while (g_running) {
        /* 1. Read Xbox 360 Controller (Port 0) & Send via UDP */
        XINPUT_STATE state;
        memset(&state, 0, sizeof(state));
        if (XInputGetState(0, &state) == ERROR_SUCCESS) {
            /* Exit shortcut: LB + RB + BACK + START */
            const WORD exitMask = XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER |
                                  XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START;
            if ((state.Gamepad.wButtons & exitMask) == exitMask) {
                g_running = false;
                break;
            }

            FX36_InputPacket pkt;
            pkt.magic        = htonl(FX36_MAGIC_INPUT);
            pkt.seq          = htonl(++inputSeq);
            pkt.buttons      = htons(state.Gamepad.wButtons);
            pkt.leftTrigger  = state.Gamepad.bLeftTrigger;
            pkt.rightTrigger = state.Gamepad.bRightTrigger;
            pkt.thumbLX      = (fx_i16)htons((fx_u16)state.Gamepad.sThumbLX);
            pkt.thumbLY      = (fx_i16)htons((fx_u16)state.Gamepad.sThumbLY);
            pkt.thumbRX      = (fx_i16)htons((fx_u16)state.Gamepad.sThumbRX);
            pkt.thumbRY      = (fx_i16)htons((fx_u16)state.Gamepad.sThumbRY);
            pkt.reserved     = 0;

            sendto(udpSock, (const char*)&pkt, sizeof(pkt), 0,
                   (sockaddr*)&phoneInputAddr, sizeof(phoneInputAddr));
        }

        /* 2. Receive Rumble Feedback via UDP (non-blocking) */
        FX36_RumblePacket rmb;
        sockaddr_in fromAddr;
        int fromLen = sizeof(fromAddr);
        int rcv = recvfrom(udpSock, (char*)&rmb, sizeof(rmb), 0, (sockaddr*)&fromAddr, &fromLen);
        if (rcv == sizeof(rmb) && ntohl(rmb.magic) == FX36_MAGIC_RUMBLE) {
            XINPUT_VIBRATION vib;
            vib.wLeftMotorSpeed  = ntohs(rmb.leftMotor);
            vib.wRightMotorSpeed = ntohs(rmb.rightMotor);
            XInputSetState(0, &vib);
        }

        /* 3. Decode Latest JPEG Frame into D3D9 Texture if Available */
        unsigned int copySize = 0;
        int frameW = 0, frameH = 0;
        EnterCriticalSection(&g_frameLock);
        if (g_hasNewFrame) {
            copySize = g_jpegReadySize;
            frameW   = g_jpegReadyW;
            frameH   = g_jpegReadyH;
            memcpy(localJpeg, g_jpegReadyBuf, copySize);
            g_hasNewFrame = false;
        }
        LeaveCriticalSection(&g_frameLock);

        if (copySize > 0 && frameW > 0 && frameH > 0) {
            EnsureFrameTexture(frameW, frameH);
            if (g_frameTex) {
                IDirect3DSurface9* surf = NULL;
                if (SUCCEEDED(g_frameTex->GetSurfaceLevel(0, &surf))) {
                    D3DXLoadSurfaceFromFileInMemory(
                        surf, NULL, NULL,
                        localJpeg, copySize,
                        NULL, D3DX_FILTER_NONE, 0, NULL
                    );
                    surf->Release();
                }
            }
        }

        /* 4. Render Frame (or Status Color when Waiting for Connection) */
        D3DCOLOR bgColor = g_connected ? D3DCOLOR_XRGB(16, 16, 16) : D3DCOLOR_XRGB(45, 28, 12);
        g_device->Clear(0, NULL, D3DCLEAR_TARGET, bgColor, 1.0f, 0);
        g_device->BeginScene();

        if (g_frameTex) {
            g_device->SetVertexShader(g_vs);
            g_device->SetPixelShader(g_ps);
            g_device->SetVertexDeclaration(g_vdecl);
            g_device->SetTexture(0, g_frameTex);
            g_device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            g_device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            g_device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            g_device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            g_device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, g_quadVerts, sizeof(QuadVertex));
        }

        g_device->EndScene();
        g_device->Present(NULL, NULL, NULL, NULL);
    }

    /* Clean Shutdown & Return to Aurora */
    XINPUT_VIBRATION stopVib = { 0, 0 };
    XInputSetState(0, &stopVib);

    if (hVideoThread) {
        WaitForSingleObject(hVideoThread, 2000);
        CloseHandle(hVideoThread);
    }
    closesocket(udpSock);
    DeleteCriticalSection(&g_frameLock);
    free(g_jpegReadyBuf);
    free(localJpeg);

    XLaunchNewImage("", 0);
}
