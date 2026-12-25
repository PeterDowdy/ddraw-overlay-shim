/*
 * ddraw-overlay-shim: DirectDraw 7 hardware overlay shim for Wine/Proton & modern Windows.
 *
 * Copyright (c) 2026 Peter Dowdy
 * SPDX-License-Identifier: MIT
 *
 * Forwards DirectDrawCreate() to the real system ddraw.dll and implements
 * DirectDrawCreateEx() with software-composited hardware overlay emulation
 * (YV12, I420/IYUV, YUY2, UYVY, RGB565/555, RGB32) presented on a borderless,
 * click-through topmost window so DXVK/D3D9 and DirectDraw video players
 * (such as GOG's theovorb.dll or legacy Bink/DirectShow overlays) don't conflict.
 */

#define WIN32_LEAN_AND_MEAN
#define CINTERFACE
#define COBJMACROS
#include <windows.h>
#include <ddraw.h>
#include <d3d9.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef FOURCC_YV12
#define FOURCC_YV12 MAKEFOURCC('Y','V','1','2')
#endif
#ifndef FOURCC_I420
#define FOURCC_I420 MAKEFOURCC('I','4','2','0')
#endif
#ifndef FOURCC_IYUV
#define FOURCC_IYUV MAKEFOURCC('I','Y','U','V')
#endif
#ifndef FOURCC_YUY2
#define FOURCC_YUY2 MAKEFOURCC('Y','U','Y','2')
#endif
#ifndef FOURCC_UYVY
#define FOURCC_UYVY MAKEFOURCC('U','Y','V','Y')
#endif

static const DWORD g_supported_fourcc[] = {
    FOURCC_YV12,
    FOURCC_I420,
    FOURCC_IYUV,
    FOURCC_YUY2,
    FOURCC_UYVY,
};
#define NUM_SUPPORTED_FOURCC (sizeof(g_supported_fourcc) / sizeof(g_supported_fourcc[0]))

typedef enum OverlayFormat {
    FMT_YV12 = 0,
    FMT_I420,
    FMT_YUY2,
    FMT_UYVY,
    FMT_RGB32,
    FMT_RGB565,
    FMT_RGB555,
} OverlayFormat;

typedef HRESULT (WINAPI *PFN_DirectDrawCreate)(GUID *, LPDIRECTDRAW *, IUnknown *);
typedef IDirect3D9 *(WINAPI *PFN_Direct3DCreate9)(UINT);

static HMODULE g_sys_ddraw = NULL;
static HINSTANCE g_hinst = NULL;
static int g_log_enabled = -1;

static void shim_log(const char *fmt, ...) {
    if (g_log_enabled == -1) {
        char buf[16];
        DWORD n = GetEnvironmentVariableA("DDRAW_OVERLAY_LOG", buf, sizeof(buf));
        g_log_enabled = (n > 0 && buf[0] != '0') ? 1 : 0;
    }
    if (!g_log_enabled) return;
    FILE *f = fopen("ddraw_overlay_shim.log", "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    fprintf(f, "\n");
    va_end(ap);
    fclose(f);
}

static HMODULE load_sys_ddraw(void) {
    if (!g_sys_ddraw) {
        char path[MAX_PATH];
        UINT len = GetSystemDirectoryA(path, MAX_PATH - 16);
        if (len > 0) {
            strcpy(path + len, "\\ddraw.dll");
            g_sys_ddraw = LoadLibraryA(path);
        }
    }
    return g_sys_ddraw;
}

/* ---------------- Overlay presentation window (dedicated thread) ---------------- */

#define WM_OVERLAY_UPDATE (WM_APP + 1)
#define WM_OVERLAY_SHOW   (WM_APP + 2)
#define WM_OVERLAY_HIDE   (WM_APP + 3)

typedef struct OverlayWindow {
    CRITICAL_SECTION cs;
    HANDLE thread;
    HANDLE ready_event;
    HANDLE frame_event;
    HWND hwnd;
    int width;
    int height;
    int screen_w;
    int screen_h;
    RECT src_rect;
    int has_src_rect;
    RECT dest_rect;
    int visible;
    int bars_dirty;
    HDC mem_dc[2];
    HBITMAP dib[2];
    HBITMAP old_bmp[2];
    uint32_t *rgb[2];       /* double-buffered top-down BGRA32 DIBSections */
    IDirect3D9 *d3d9;
    IDirect3DDevice9 *d3d9_dev;
    IDirect3DSurface9 *d3d9_surf;
    int d3d9_w;
    int d3d9_h;
    volatile LONG front_idx;
} OverlayWindow;

static void overlay_d3d9_destroy(OverlayWindow *ow) {
    if (!ow) return;
    if (ow->d3d9_surf) { IDirect3DSurface9_Release(ow->d3d9_surf); ow->d3d9_surf = NULL; }
    if (ow->d3d9_dev)  { IDirect3DDevice9_Release(ow->d3d9_dev);   ow->d3d9_dev  = NULL; }
    if (ow->d3d9)      { IDirect3D9_Release(ow->d3d9);             ow->d3d9      = NULL; }
    ow->d3d9_w = 0;
    ow->d3d9_h = 0;
}

static int overlay_d3d9_ensure(OverlayWindow *ow, HWND hwnd, int sw, int sh) {
    if (ow->d3d9_dev && ow->d3d9_surf && ow->d3d9_w == sw && ow->d3d9_h == sh) {
        return 1;
    }
    overlay_d3d9_destroy(ow);
    HMODULE mod = LoadLibraryA("d3d9.dll");
    if (!mod) return 0;
    PFN_Direct3DCreate9 pCreate = (PFN_Direct3DCreate9)(void *)GetProcAddress(mod, "Direct3DCreate9");
    if (!pCreate) return 0;
    ow->d3d9 = pCreate(D3D_SDK_VERSION);
    if (!ow->d3d9) return 0;

    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.BackBufferWidth = (UINT)sw;
    pp.BackBufferHeight = (UINT)sh;
    pp.hDeviceWindow = hwnd;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    HRESULT hr = IDirect3D9_CreateDevice(
        ow->d3d9, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED | D3DCREATE_NOWINDOWCHANGES,
        &pp, &ow->d3d9_dev);
    if (FAILED(hr) || !ow->d3d9_dev) {
        overlay_d3d9_destroy(ow);
        return 0;
    }
    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(
        ow->d3d9_dev, (UINT)ow->width, (UINT)ow->height,
        D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &ow->d3d9_surf, NULL);
    if (FAILED(hr) || !ow->d3d9_surf) {
        overlay_d3d9_destroy(ow);
        return 0;
    }
    ow->d3d9_w = sw;
    ow->d3d9_h = sh;
    shim_log("D3D9 overlay presenter initialized (%dx%d -> %dx%d)", ow->width, ow->height, sw, sh);
    return 1;
}

static int overlay_present_d3d9(OverlayWindow *ow, HWND hwnd) {
    RECT cr;
    GetClientRect(hwnd, &cr);
    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    if (cw <= 0 || ch <= 0) return 0;
    if (!overlay_d3d9_ensure(ow, hwnd, cw, ch)) return 0;

    EnterCriticalSection(&ow->cs);
    RECT dr = ow->dest_rect;
    int has_src = ow->has_src_rect;
    RECT sr = ow->src_rect;
    LeaveCriticalSection(&ow->cs);

    if (dr.right - dr.left <= 0 || dr.bottom - dr.top <= 0) {
        dr = cr;
    }
    if (!has_src || sr.right - sr.left <= 0 || sr.bottom - sr.top <= 0) {
        sr.left = 0; sr.top = 0; sr.right = ow->width; sr.bottom = ow->height;
    }

    LONG fi = InterlockedCompareExchange(&ow->front_idx, 0, 0);
    if (!ow->rgb[fi]) return 0;

    D3DLOCKED_RECT lr;
    if (FAILED(IDirect3DSurface9_LockRect(ow->d3d9_surf, &lr, NULL, 0))) return 0;
    const uint8_t *src = (const uint8_t *)ow->rgb[fi];
    uint8_t *dst = (uint8_t *)lr.pBits;
    size_t row_bytes = (size_t)ow->width * 4;
    for (int y = 0; y < ow->height; y++) {
        memcpy(dst + (size_t)y * lr.Pitch, src + (size_t)y * row_bytes, row_bytes);
    }
    IDirect3DSurface9_UnlockRect(ow->d3d9_surf);

    IDirect3DSurface9 *bb = NULL;
    if (FAILED(IDirect3DDevice9_GetBackBuffer(ow->d3d9_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) {
        return 0;
    }
    IDirect3DDevice9_Clear(ow->d3d9_dev, 0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
    IDirect3DDevice9_StretchRect(ow->d3d9_dev, ow->d3d9_surf, &sr, bb, &dr, D3DTEXF_LINEAR);
    IDirect3DSurface9_Release(bb);
    HRESULT hr = IDirect3DDevice9_Present(ow->d3d9_dev, NULL, NULL, NULL, NULL);
    return SUCCEEDED(hr);
}

static void overlay_blit(OverlayWindow *ow, HWND hwnd, HDC hdc, int force_bars) {
    if (!ow || !hdc || ow->width <= 0 || ow->height <= 0) return;
    RECT cr;
    GetClientRect(hwnd, &cr);
    EnterCriticalSection(&ow->cs);
    RECT dr = ow->dest_rect;
    int has_src = ow->has_src_rect;
    RECT sr = ow->src_rect;
    int bars_dirty = force_bars || ow->bars_dirty;
    ow->bars_dirty = 0;
    LeaveCriticalSection(&ow->cs);

    int dw = dr.right - dr.left;
    int dh = dr.bottom - dr.top;
    if (dw <= 0 || dh <= 0) {
        dr = cr;
        dw = cr.right;
        dh = cr.bottom;
    }
    int sx = 0, sy = 0, sw = ow->width, sh = ow->height;
    if (has_src) {
        sx = sr.left;
        sy = sr.top;
        sw = sr.right - sr.left;
        sh = sr.bottom - sr.top;
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        if (sw <= 0 || sx + sw > ow->width) sw = ow->width - sx;
        if (sh <= 0 || sy + sh > ow->height) sh = ow->height - sy;
    }
    if (bars_dirty) {
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        if (dr.top > 0) {
            RECT bar = { 0, 0, cr.right, dr.top };
            FillRect(hdc, &bar, black);
        }
        if (dr.bottom < cr.bottom) {
            RECT bar = { 0, dr.bottom, cr.right, cr.bottom };
            FillRect(hdc, &bar, black);
        }
        if (dr.left > 0) {
            RECT bar = { 0, dr.top, dr.left, dr.bottom };
            FillRect(hdc, &bar, black);
        }
        if (dr.right < cr.right) {
            RECT bar = { dr.right, dr.top, cr.right, dr.bottom };
            FillRect(hdc, &bar, black);
        }
    }
    LONG fi = InterlockedCompareExchange(&ow->front_idx, 0, 0);
    if (ow->mem_dc[fi]) {
        SetStretchBltMode(hdc, COLORONCOLOR);
        StretchBlt(hdc, dr.left, dr.top, dw, dh,
                   ow->mem_dc[fi], sx, sy, sw, sh, SRCCOPY);
    }
}

static LRESULT CALLBACK overlay_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    OverlayWindow *ow = (OverlayWindow *)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_CREATE: {
            CREATESTRUCTA *cs = (CREATESTRUCTA *)lp;
            SetWindowLongPtrA(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_OVERLAY_SHOW: {
            if (!ow) return 0;
            EnterCriticalSection(&ow->cs);
            int sw = ow->screen_w > 0 ? ow->screen_w : GetSystemMetrics(SM_CXSCREEN);
            int sh = ow->screen_h > 0 ? ow->screen_h : GetSystemMetrics(SM_CYSCREEN);
            ow->visible = 1;
            ow->bars_dirty = 1;
            LeaveCriticalSection(&ow->cs);
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, sw, sh,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(hwnd, NULL, FALSE);
            UpdateWindow(hwnd);
            return 0;
        }
        case WM_OVERLAY_HIDE: {
            if (!ow) return 0;
            EnterCriticalSection(&ow->cs);
            ow->visible = 0;
            LeaveCriticalSection(&ow->cs);
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        case WM_OVERLAY_UPDATE: {
            if (!ow) return 0;
            if (!overlay_present_d3d9(ow, hwnd)) {
                HDC hdc = GetDC(hwnd);
                if (hdc) {
                    overlay_blit(ow, hwnd, hdc, 0);
                    ReleaseDC(hwnd, hdc);
                }
            }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            if (!overlay_present_d3d9(ow, hwnd)) {
                overlay_blit(ow, hwnd, hdc, 1);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static DWORD WINAPI overlay_thread_proc(LPVOID param) {
    OverlayWindow *ow = (OverlayWindow *)param;
    static const char *cls_name = "DDrawOverlayShim_Class";
    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = overlay_wndproc;
    wc.hInstance = g_hinst;
    wc.lpszClassName = cls_name;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);

    ow->hwnd = CreateWindowExA(
        WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW,
        cls_name, "DDraw Overlay",
        WS_POPUP,
        0, 0, 1, 1,
        NULL, NULL, g_hinst, ow);

    HDC screen_dc = GetDC(ow->hwnd);
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = ow->width;
    bmi.bmiHeader.biHeight = -ow->height; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    overlay_d3d9_destroy(ow);
    for (int i = 0; i < 2; i++) {
        ow->mem_dc[i] = CreateCompatibleDC(screen_dc);
        void *bits = NULL;
        ow->dib[i] = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (ow->dib[i] && bits) {
            ow->rgb[i] = (uint32_t *)bits;
            memset(bits, 0, (size_t)ow->width * (size_t)ow->height * 4);
            ow->old_bmp[i] = (HBITMAP)SelectObject(ow->mem_dc[i], ow->dib[i]);
        }
    }
    if (screen_dc) ReleaseDC(ow->hwnd, screen_dc);

    SetEvent(ow->ready_event);

    MSG msg;
    int running = 1;
    while (running) {
        DWORD wr = MsgWaitForMultipleObjects(1, &ow->frame_event, FALSE, INFINITE, QS_ALLINPUT);
        if (wr == WAIT_OBJECT_0) {
            if (ow->visible && ow->hwnd) {
                if (!overlay_present_d3d9(ow, ow->hwnd)) {
                    HDC hdc = GetDC(ow->hwnd);
                    if (hdc) {
                        overlay_blit(ow, ow->hwnd, hdc, 0);
                        ReleaseDC(ow->hwnd, hdc);
                    }
                }
            }
        }
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = 0;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }

    overlay_d3d9_destroy(ow);
    for (int i = 0; i < 2; i++) {
        if (ow->mem_dc[i]) {
            if (ow->old_bmp[i]) SelectObject(ow->mem_dc[i], ow->old_bmp[i]);
            DeleteDC(ow->mem_dc[i]);
            ow->mem_dc[i] = NULL;
        }
        if (ow->dib[i]) {
            DeleteObject(ow->dib[i]);
            ow->dib[i] = NULL;
        }
        ow->rgb[i] = NULL;
    }
    return 0;
}

static OverlayWindow *overlay_window_create(int w, int h) {
    OverlayWindow *ow = (OverlayWindow *)calloc(1, sizeof(OverlayWindow));
    if (!ow) return NULL;
    InitializeCriticalSection(&ow->cs);
    ow->width = w;
    ow->height = h;
    ow->ready_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    ow->frame_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    ow->thread = CreateThread(NULL, 0, overlay_thread_proc, ow, 0, NULL);
    if (ow->ready_event) {
        WaitForSingleObject(ow->ready_event, 3000);
        CloseHandle(ow->ready_event);
        ow->ready_event = NULL;
    }
    return ow;
}

static void overlay_window_destroy(OverlayWindow *ow) {
    if (!ow) return;
    if (ow->hwnd) {
        PostMessageA(ow->hwnd, WM_CLOSE, 0, 0);
    }
    if (ow->thread) {
        WaitForSingleObject(ow->thread, 2000);
        CloseHandle(ow->thread);
    }
    if (ow->frame_event) CloseHandle(ow->frame_event);
    DeleteCriticalSection(&ow->cs);
    free(ow);
}

/* ---------------- Pixel format converters -> BGRA32 ---------------- */

static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

static inline uint32_t yuv_to_bgra(int y_val, int u_val, int v_val) {
    int Y = y_val - 16;
    int U = u_val - 128;
    int V = v_val - 128;
    int C = 298 * Y + 128;
    uint8_t r = clamp_u8((C + 409 * V) >> 8);
    uint8_t g = clamp_u8((C - 100 * U - 208 * V) >> 8);
    uint8_t b = clamp_u8((C + 516 * U) >> 8);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void convert_planar_420(const uint8_t *buf, int w, int h, int pitch, int swap_uv, uint32_t *dst) {
    const uint8_t *y_plane = buf;
    const uint8_t *p1 = y_plane + (size_t)pitch * h;
    const uint8_t *p2 = p1 + ((size_t)pitch * h) / 4;
    const uint8_t *v_plane = swap_uv ? p1 : p2;
    const uint8_t *u_plane = swap_uv ? p2 : p1;
    int uv_pitch = pitch / 2;

    for (int y = 0; y < h; y++) {
        const uint8_t *y_row = y_plane + (size_t)y * pitch;
        const uint8_t *v_row = v_plane + (size_t)(y >> 1) * uv_pitch;
        const uint8_t *u_row = u_plane + (size_t)(y >> 1) * uv_pitch;
        uint32_t *out = dst + (size_t)y * w;
        int x = 0;
        for (; x + 1 < w; x += 2) {
            int U = (int)u_row[x >> 1] - 128;
            int V = (int)v_row[x >> 1] - 128;
            int r_add = 409 * V;
            int g_add = -100 * U - 208 * V;
            int b_add = 516 * U;

            int C0 = 298 * ((int)y_row[x] - 16) + 128;
            out[x] = ((uint32_t)clamp_u8((C0 + r_add) >> 8) << 16) |
                     ((uint32_t)clamp_u8((C0 + g_add) >> 8) << 8) |
                     (uint32_t)clamp_u8((C0 + b_add) >> 8);

            int C1 = 298 * ((int)y_row[x + 1] - 16) + 128;
            out[x + 1] = ((uint32_t)clamp_u8((C1 + r_add) >> 8) << 16) |
                         ((uint32_t)clamp_u8((C1 + g_add) >> 8) << 8) |
                         (uint32_t)clamp_u8((C1 + b_add) >> 8);
        }
        if (x < w) {
            out[x] = yuv_to_bgra(y_row[x], u_row[x >> 1], v_row[x >> 1]);
        }
    }
}

static void convert_packed_422(const uint8_t *buf, int w, int h, int pitch, int is_uyvy, uint32_t *dst) {
    for (int y = 0; y < h; y++) {
        const uint8_t *row = buf + (size_t)y * pitch;
        uint32_t *out = dst + (size_t)y * w;
        for (int x = 0; x + 1 < w; x += 2) {
            int y0, u, y1, v;
            if (is_uyvy) {
                u  = row[x * 2 + 0];
                y0 = row[x * 2 + 1];
                v  = row[x * 2 + 2];
                y1 = row[x * 2 + 3];
            } else {
                y0 = row[x * 2 + 0];
                u  = row[x * 2 + 1];
                y1 = row[x * 2 + 2];
                v  = row[x * 2 + 3];
            }
            out[x]     = yuv_to_bgra(y0, u, v);
            out[x + 1] = yuv_to_bgra(y1, u, v);
        }
    }
}

static void convert_surface_to_bgra(const uint8_t *buf, OverlayFormat fmt, int w, int h, int pitch, uint32_t *dst) {
    switch (fmt) {
        case FMT_YV12:
            convert_planar_420(buf, w, h, pitch, 1, dst);
            break;
        case FMT_I420:
            convert_planar_420(buf, w, h, pitch, 0, dst);
            break;
        case FMT_YUY2:
            convert_packed_422(buf, w, h, pitch, 0, dst);
            break;
        case FMT_UYVY:
            convert_packed_422(buf, w, h, pitch, 1, dst);
            break;
        case FMT_RGB32:
            for (int y = 0; y < h; y++) {
                memcpy(dst + (size_t)y * w, buf + (size_t)y * pitch, (size_t)w * 4);
            }
            break;
        case FMT_RGB565:
            for (int y = 0; y < h; y++) {
                const uint16_t *row = (const uint16_t *)(buf + (size_t)y * pitch);
                uint32_t *out = dst + (size_t)y * w;
                for (int x = 0; x < w; x++) {
                    uint16_t p = row[x];
                    uint8_t r = (uint8_t)(((p >> 11) & 0x1F) * 255 / 31);
                    uint8_t g = (uint8_t)(((p >> 5)  & 0x3F) * 255 / 63);
                    uint8_t b = (uint8_t)((p & 0x1F) * 255 / 31);
                    out[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
                }
            }
            break;
        case FMT_RGB555:
            for (int y = 0; y < h; y++) {
                const uint16_t *row = (const uint16_t *)(buf + (size_t)y * pitch);
                uint32_t *out = dst + (size_t)y * w;
                for (int x = 0; x < w; x++) {
                    uint16_t p = row[x];
                    uint8_t r = (uint8_t)(((p >> 10) & 0x1F) * 255 / 31);
                    uint8_t g = (uint8_t)(((p >> 5)  & 0x1F) * 255 / 31);
                    uint8_t b = (uint8_t)((p & 0x1F) * 255 / 31);
                    out[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
                }
            }
            break;
    }
}

/* ---------------- Fake IDirectDrawSurface7 ---------------- */

typedef struct FakeSurface7 {
    IDirectDrawSurface7 iface;
    LONG ref;
    int is_primary;
    int is_backbuffer;
    OverlayFormat fmt;
    DDPIXELFORMAT ddpf;
    int width;
    int height;
    int pitch;
    uint8_t *pixels;
    struct FakeSurface7 *back;
    OverlayWindow *ow;
} FakeSurface7;

static void surface_present(FakeSurface7 *s) {
    if (!s || !s->ow || !s->pixels) return;
    LONG back_idx = 1 - InterlockedCompareExchange(&s->ow->front_idx, 0, 0);
    if (!s->ow->rgb[back_idx]) return;
    convert_surface_to_bgra(s->pixels, s->fmt, s->width, s->height, s->pitch, s->ow->rgb[back_idx]);
    InterlockedExchange(&s->ow->front_idx, back_idx);
    if (s->ow->frame_event) {
        SetEvent(s->ow->frame_event);
    }
}

static HRESULT WINAPI surf_QueryInterface(IDirectDrawSurface7 *This, REFIID riid, void **ppv) {
    (void)riid;
    *ppv = This;
    IDirectDrawSurface7_AddRef(This);
    return S_OK;
}

static ULONG WINAPI surf_AddRef(IDirectDrawSurface7 *This) {
    FakeSurface7 *s = (FakeSurface7 *)This;
    return InterlockedIncrement(&s->ref);
}

static ULONG WINAPI surf_Release(IDirectDrawSurface7 *This) {
    FakeSurface7 *s = (FakeSurface7 *)This;
    /* Backbuffer lifetime is tied to its parent complex overlay surface
     * (some players call GetAttachedSurface then immediately Release on it). */
    if (s->is_backbuffer) {
        if (s->ref > 1) return InterlockedDecrement(&s->ref);
        return 1;
    }
    ULONG r = InterlockedDecrement(&s->ref);
    if (r == 0) {
        if (s->ow) {
            overlay_window_destroy(s->ow);
            s->ow = NULL;
        }
        if (s->back) {
            free(s->back->pixels);
            free(s->back);
            s->back = NULL;
        }
        free(s->pixels);
        free(s);
    }
    return r;
}

static HRESULT WINAPI surf_stub0(IDirectDrawSurface7 *This) { (void)This; return DD_OK; }
static HRESULT WINAPI surf_stub1(IDirectDrawSurface7 *This, void *a) { (void)This; (void)a; return DD_OK; }
static HRESULT WINAPI surf_stub2(IDirectDrawSurface7 *This, void *a, void *b) { (void)This; (void)a; (void)b; return DD_OK; }
static HRESULT WINAPI surf_stub3(IDirectDrawSurface7 *This, void *a, void *b, void *c) { (void)This; (void)a; (void)b; (void)c; return DD_OK; }
static HRESULT WINAPI surf_stub4(IDirectDrawSurface7 *This, void *a, void *b, void *c, void *d) { (void)This; (void)a; (void)b; (void)c; (void)d; return DD_OK; }
static HRESULT WINAPI surf_stub5(IDirectDrawSurface7 *This, void *a, void *b, void *c, void *d, void *e) { (void)This; (void)a; (void)b; (void)c; (void)d; (void)e; return DD_OK; }

static HRESULT WINAPI surf_Flip(IDirectDrawSurface7 *This, LPDIRECTDRAWSURFACE7 target, DWORD flags) {
    (void)target; (void)flags;
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (s->back && s->pixels && s->back->pixels) {
        uint8_t *tmp = s->pixels;
        s->pixels = s->back->pixels;
        s->back->pixels = tmp;
        surface_present(s);
    }
    return DD_OK;
}

static HRESULT WINAPI surf_GetAttachedSurface(IDirectDrawSurface7 *This, LPDDSCAPS2 caps, LPDIRECTDRAWSURFACE7 *out) {
    (void)caps;
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (!out || !s->back) return DDERR_NOTFOUND;
    *out = &s->back->iface;
    IDirectDrawSurface7_AddRef(*out);
    return DD_OK;
}

static HRESULT WINAPI surf_GetCaps(IDirectDrawSurface7 *This, LPDDSCAPS2 caps) {
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (!caps) return DDERR_INVALIDPARAMS;
    memset(caps, 0, sizeof(*caps));
    if (s->is_primary) {
        caps->dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_VIDEOMEMORY;
    } else if (s->is_backbuffer) {
        caps->dwCaps = DDSCAPS_OVERLAY | DDSCAPS_BACKBUFFER | DDSCAPS_VIDEOMEMORY;
    } else {
        caps->dwCaps = DDSCAPS_OVERLAY | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VIDEOMEMORY;
    }
    return DD_OK;
}

static HRESULT WINAPI surf_GetColorKey(IDirectDrawSurface7 *This, DWORD flags, LPDDCOLORKEY ck) {
    (void)This; (void)flags;
    if (ck) { ck->dwColorSpaceLowValue = 0; ck->dwColorSpaceHighValue = 0; }
    return DD_OK;
}

static HRESULT WINAPI surf_GetOverlayPosition(IDirectDrawSurface7 *This, LPLONG x, LPLONG y) {
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (!s->ow) return DDERR_GENERIC;
    EnterCriticalSection(&s->ow->cs);
    if (x) *x = s->ow->dest_rect.left;
    if (y) *y = s->ow->dest_rect.top;
    LeaveCriticalSection(&s->ow->cs);
    return DD_OK;
}

static HRESULT WINAPI surf_GetPixelFormat(IDirectDrawSurface7 *This, LPDDPIXELFORMAT pf) {
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (!pf) return DDERR_INVALIDPARAMS;
    DWORD sz = pf->dwSize ? pf->dwSize : sizeof(DDPIXELFORMAT);
    memcpy(pf, &s->ddpf, sz < sizeof(DDPIXELFORMAT) ? sz : sizeof(DDPIXELFORMAT));
    pf->dwSize = sz;
    return DD_OK;
}

static HRESULT WINAPI surf_GetSurfaceDesc(IDirectDrawSurface7 *This, LPDDSURFACEDESC2 desc) {
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (!desc) return DDERR_INVALIDPARAMS;
    DWORD sz = desc->dwSize ? desc->dwSize : sizeof(DDSURFACEDESC2);
    memset(desc, 0, sz);
    desc->dwSize = sz;
    desc->dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT;
    desc->dwWidth = s->width;
    desc->dwHeight = s->height;
    desc->lPitch = s->pitch;
    desc->ddpfPixelFormat = s->ddpf;
    if (s->is_primary) {
        desc->ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_VIDEOMEMORY;
    } else {
        desc->ddsCaps.dwCaps = DDSCAPS_OVERLAY | DDSCAPS_VIDEOMEMORY;
    }
    return DD_OK;
}

static HRESULT WINAPI surf_IsLost(IDirectDrawSurface7 *This) {
    (void)This;
    return DD_OK;
}

static HRESULT WINAPI surf_Lock(IDirectDrawSurface7 *This, LPRECT rect, LPDDSURFACEDESC2 desc, DWORD flags, HANDLE evt) {
    (void)rect; (void)flags; (void)evt;
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (!desc) return DDERR_INVALIDPARAMS;
    surf_GetSurfaceDesc(This, desc);
    desc->dwFlags |= DDSD_LPSURFACE;
    desc->lpSurface = s->pixels;
    return DD_OK;
}

static HRESULT WINAPI surf_SetOverlayPosition(IDirectDrawSurface7 *This, LONG x, LONG y) {
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (!s->ow) return DD_OK;
    EnterCriticalSection(&s->ow->cs);
    int w = s->ow->dest_rect.right - s->ow->dest_rect.left;
    int h = s->ow->dest_rect.bottom - s->ow->dest_rect.top;
    s->ow->dest_rect.left = x;
    s->ow->dest_rect.top = y;
    s->ow->dest_rect.right = x + w;
    s->ow->dest_rect.bottom = y + h;
    LeaveCriticalSection(&s->ow->cs);
    if (s->ow->hwnd && s->ow->visible) {
        PostMessageA(s->ow->hwnd, WM_OVERLAY_UPDATE, 0, 0);
    }
    return DD_OK;
}

static HRESULT WINAPI surf_Unlock(IDirectDrawSurface7 *This, LPRECT rect) {
    (void)rect;
    FakeSurface7 *s = (FakeSurface7 *)This;
    /* If a single-buffered overlay is unlocked directly, present it immediately. */
    if (!s->is_primary && !s->is_backbuffer && !s->back && s->ow && s->ow->visible) {
        surface_present(s);
    }
    return DD_OK;
}

static HRESULT WINAPI surf_UpdateOverlay(IDirectDrawSurface7 *This, LPRECT src, LPDIRECTDRAWSURFACE7 dest, LPRECT dst_rect, DWORD flags, LPDDOVERLAYFX fx) {
    (void)fx;
    FakeSurface7 *s = (FakeSurface7 *)This;
    if (!s->ow) return DD_OK;
    if (flags & DDOVER_HIDE) {
        shim_log("UpdateOverlay: HIDE");
        if (s->ow->hwnd) PostMessageA(s->ow->hwnd, WM_OVERLAY_HIDE, 0, 0);
        return DD_OK;
    }
    EnterCriticalSection(&s->ow->cs);
    if (src) {
        s->ow->src_rect = *src;
        s->ow->has_src_rect = 1;
    } else {
        s->ow->has_src_rect = 0;
    }
    if (dst_rect) {
        s->ow->dest_rect = *dst_rect;
        s->ow->bars_dirty = 1;
    }
    if (dest) {
        FakeSurface7 *p = (FakeSurface7 *)dest;
        s->ow->screen_w = p->width;
        s->ow->screen_h = p->height;
    }
    LeaveCriticalSection(&s->ow->cs);

    if (flags & DDOVER_SHOW) {
        shim_log("UpdateOverlay: SHOW dst=(%ld,%ld,%ld,%ld)",
                 dst_rect ? dst_rect->left : 0, dst_rect ? dst_rect->top : 0,
                 dst_rect ? dst_rect->right : 0, dst_rect ? dst_rect->bottom : 0);
        surface_present(s);
        if (s->ow->hwnd) PostMessageA(s->ow->hwnd, WM_OVERLAY_SHOW, 0, 0);
    }
    return DD_OK;
}

static IDirectDrawSurface7Vtbl g_surf7_vtbl = {
    surf_QueryInterface,
    surf_AddRef,
    surf_Release,
    (void *)surf_stub1, /* AddAttachedSurface */
    (void *)surf_stub1, /* AddOverlayDirtyRect */
    (void *)surf_stub5, /* Blt */
    (void *)surf_stub3, /* BltBatch */
    (void *)surf_stub5, /* BltFast */
    (void *)surf_stub2, /* DeleteAttachedSurface */
    (void *)surf_stub2, /* EnumAttachedSurfaces */
    (void *)surf_stub3, /* EnumOverlayZOrders */
    surf_Flip,
    surf_GetAttachedSurface,
    (void *)surf_stub1, /* GetBltStatus */
    surf_GetCaps,
    (void *)surf_stub1, /* GetClipper */
    surf_GetColorKey,
    (void *)surf_stub1, /* GetDC */
    (void *)surf_stub1, /* GetFlipStatus */
    surf_GetOverlayPosition,
    (void *)surf_stub1, /* GetPalette */
    surf_GetPixelFormat,
    surf_GetSurfaceDesc,
    (void *)surf_stub2, /* Initialize */
    surf_IsLost,
    surf_Lock,
    (void *)surf_stub1, /* ReleaseDC */
    (void *)surf_stub0, /* Restore */
    (void *)surf_stub1, /* SetClipper */
    (void *)surf_stub2, /* SetColorKey */
    surf_SetOverlayPosition,
    (void *)surf_stub1, /* SetPalette */
    surf_Unlock,
    surf_UpdateOverlay,
    (void *)surf_stub1, /* UpdateOverlayDisplay */
    (void *)surf_stub2, /* UpdateOverlayZOrder */
    (void *)surf_stub1, /* GetDDInterface */
    (void *)surf_stub1, /* PageLock */
    (void *)surf_stub1, /* PageUnlock */
    (void *)surf_stub2, /* SetSurfaceDesc */
    (void *)surf_stub4, /* SetPrivateData */
    (void *)surf_stub3, /* GetPrivateData */
    (void *)surf_stub1, /* FreePrivateData */
    (void *)surf_stub1, /* GetUniquenessValue */
    (void *)surf_stub0, /* ChangeUniquenessValue */
    (void *)surf_stub1, /* SetPriority */
    (void *)surf_stub1, /* GetPriority */
    (void *)surf_stub1, /* SetLOD */
    (void *)surf_stub1, /* GetLOD */
};

/* ---------------- Fake IDirectDraw7 ---------------- */

typedef struct FakeDD7 {
    IDirectDraw7 iface;
    LONG ref;
} FakeDD7;

static HRESULT WINAPI dd7_QueryInterface(IDirectDraw7 *This, REFIID riid, void **ppv) {
    (void)riid;
    *ppv = This;
    IDirectDraw7_AddRef(This);
    return S_OK;
}

static ULONG WINAPI dd7_AddRef(IDirectDraw7 *This) {
    FakeDD7 *d = (FakeDD7 *)This;
    return InterlockedIncrement(&d->ref);
}

static ULONG WINAPI dd7_Release(IDirectDraw7 *This) {
    FakeDD7 *d = (FakeDD7 *)This;
    ULONG r = InterlockedDecrement(&d->ref);
    if (r == 0) free(d);
    return r;
}

static HRESULT WINAPI dd7_stub0(IDirectDraw7 *This) { (void)This; return DD_OK; }
static HRESULT WINAPI dd7_stub1(IDirectDraw7 *This, void *a) { (void)This; (void)a; return DD_OK; }
static HRESULT WINAPI dd7_stub2(IDirectDraw7 *This, void *a, void *b) { (void)This; (void)a; (void)b; return DD_OK; }
static HRESULT WINAPI dd7_stub3(IDirectDraw7 *This, void *a, void *b, void *c) { (void)This; (void)a; (void)b; (void)c; return DD_OK; }
static HRESULT WINAPI dd7_stub4(IDirectDraw7 *This, void *a, void *b, void *c, void *d) { (void)This; (void)a; (void)b; (void)c; (void)d; return DD_OK; }
static HRESULT WINAPI dd7_stub5(IDirectDraw7 *This, void *a, void *b, void *c, void *d, void *e) { (void)This; (void)a; (void)b; (void)c; (void)d; (void)e; return DD_OK; }

static int parse_overlay_format(const DDSURFACEDESC2 *desc, OverlayFormat *fmt_out, DDPIXELFORMAT *ddpf_out, int w, int h, int *pitch_out, size_t *buf_sz_out) {
    DDPIXELFORMAT pf;
    memset(&pf, 0, sizeof(pf));
    pf.dwSize = sizeof(pf);

    if (desc->dwFlags & DDSD_PIXELFORMAT) {
        pf = desc->ddpfPixelFormat;
        pf.dwSize = sizeof(pf);
        if (pf.dwFlags & DDPF_FOURCC) {
            switch (pf.dwFourCC) {
                case FOURCC_YV12:
                    *fmt_out = FMT_YV12;
                    *pitch_out = (w + 15) & ~15;
                    *buf_sz_out = (size_t)(*pitch_out) * h * 3 / 2;
                    *ddpf_out = pf;
                    return 1;
                case FOURCC_I420:
                case FOURCC_IYUV:
                    *fmt_out = FMT_I420;
                    *pitch_out = (w + 15) & ~15;
                    *buf_sz_out = (size_t)(*pitch_out) * h * 3 / 2;
                    *ddpf_out = pf;
                    return 1;
                case FOURCC_YUY2:
                    *fmt_out = FMT_YUY2;
                    *pitch_out = ((w * 2) + 15) & ~15;
                    *buf_sz_out = (size_t)(*pitch_out) * h;
                    *ddpf_out = pf;
                    return 1;
                case FOURCC_UYVY:
                    *fmt_out = FMT_UYVY;
                    *pitch_out = ((w * 2) + 15) & ~15;
                    *buf_sz_out = (size_t)(*pitch_out) * h;
                    *ddpf_out = pf;
                    return 1;
                default:
                    shim_log("CreateSurface: unsupported FourCC 0x%08lx", (unsigned long)pf.dwFourCC);
                    return 0;
            }
        }
        if (pf.dwFlags & DDPF_RGB) {
            if (pf.dwRGBBitCount == 32) {
                *fmt_out = FMT_RGB32;
                *pitch_out = w * 4;
                *buf_sz_out = (size_t)(*pitch_out) * h;
                *ddpf_out = pf;
                return 1;
            }
            if (pf.dwRGBBitCount == 16) {
                *fmt_out = (pf.dwGBitMask == 0x07E0) ? FMT_RGB565 : FMT_RGB555;
                *pitch_out = ((w * 2) + 3) & ~3;
                *buf_sz_out = (size_t)(*pitch_out) * h;
                *ddpf_out = pf;
                return 1;
            }
        }
    }

    /* Default fallback: YV12 */
    pf.dwFlags = DDPF_FOURCC;
    pf.dwFourCC = FOURCC_YV12;
    *fmt_out = FMT_YV12;
    *pitch_out = (w + 15) & ~15;
    *buf_sz_out = (size_t)(*pitch_out) * h * 3 / 2;
    *ddpf_out = pf;
    return 1;
}

static void clear_surface_black(uint8_t *buf, OverlayFormat fmt, int pitch, int h, size_t sz) {
    if (!buf) return;
    if (fmt == FMT_YV12 || fmt == FMT_I420) {
        memset(buf, 0x00, (size_t)pitch * h);
        memset(buf + (size_t)pitch * h, 0x80, (size_t)pitch * h / 2);
    } else if (fmt == FMT_YUY2) {
        for (size_t i = 0; i + 1 < sz; i += 2) { buf[i] = 0x10; buf[i + 1] = 0x80; }
    } else if (fmt == FMT_UYVY) {
        for (size_t i = 0; i + 1 < sz; i += 2) { buf[i] = 0x80; buf[i + 1] = 0x10; }
    } else {
        memset(buf, 0x00, sz);
    }
}

static HRESULT WINAPI dd7_CreateSurface(IDirectDraw7 *This, LPDDSURFACEDESC2 desc, LPDIRECTDRAWSURFACE7 *out, IUnknown *outer) {
    (void)This; (void)outer;
    if (!desc || !out) return DDERR_INVALIDPARAMS;

    FakeSurface7 *s = (FakeSurface7 *)calloc(1, sizeof(FakeSurface7));
    if (!s) return E_OUTOFMEMORY;
    s->iface.lpVtbl = &g_surf7_vtbl;
    s->ref = 1;

    if (desc->ddsCaps.dwCaps & DDSCAPS_PRIMARYSURFACE) {
        s->is_primary = 1;
        HWND fg = GetForegroundWindow();
        RECT wr;
        if (fg && GetWindowRect(fg, &wr) && (wr.right - wr.left) >= 640) {
            s->width = wr.right - wr.left;
            s->height = wr.bottom - wr.top;
        } else {
            s->width = GetSystemMetrics(SM_CXSCREEN);
            s->height = GetSystemMetrics(SM_CYSCREEN);
        }
        s->pitch = s->width * 4;
        s->ddpf.dwSize = sizeof(DDPIXELFORMAT);
        s->ddpf.dwFlags = DDPF_RGB;
        s->ddpf.dwRGBBitCount = 32;
        s->ddpf.dwRBitMask = 0x00FF0000;
        s->ddpf.dwGBitMask = 0x0000FF00;
        s->ddpf.dwBBitMask = 0x000000FF;
        shim_log("CreateSurface: PRIMARY %dx%d", s->width, s->height);
    } else {
        int w = desc->dwWidth > 0 ? (int)desc->dwWidth : 640;
        int h = desc->dwHeight > 0 ? (int)desc->dwHeight : 480;
        int pitch = 0;
        size_t buf_sz = 0;
        if (!parse_overlay_format(desc, &s->fmt, &s->ddpf, w, h, &pitch, &buf_sz)) {
            free(s);
            return DDERR_INVALIDPIXELFORMAT;
        }
        s->width = w;
        s->height = h;
        s->pitch = pitch;
        s->pixels = (uint8_t *)calloc(1, buf_sz);
        clear_surface_black(s->pixels, s->fmt, pitch, h, buf_sz);
        s->ow = overlay_window_create(w, h);
        shim_log("CreateSurface: OVERLAY %dx%d fmt=%d pitch=%d", w, h, (int)s->fmt, pitch);

        int need_back = ((desc->dwFlags & DDSD_BACKBUFFERCOUNT) && desc->dwBackBufferCount > 0) ||
                        (desc->ddsCaps.dwCaps & DDSCAPS_FLIP);
        if (need_back) {
            FakeSurface7 *b = (FakeSurface7 *)calloc(1, sizeof(FakeSurface7));
            if (b) {
                b->iface.lpVtbl = &g_surf7_vtbl;
                b->ref = 1;
                b->is_backbuffer = 1;
                b->fmt = s->fmt;
                b->ddpf = s->ddpf;
                b->width = w;
                b->height = h;
                b->pitch = pitch;
                b->pixels = (uint8_t *)calloc(1, buf_sz);
                clear_surface_black(b->pixels, b->fmt, pitch, h, buf_sz);
                s->back = b;
            }
        }
    }

    *out = &s->iface;
    return DD_OK;
}

static HRESULT WINAPI dd7_GetCaps(IDirectDraw7 *This, LPDDCAPS driver_caps, LPDDCAPS hel_caps) {
    (void)This;
    if (driver_caps) {
        DWORD sz = driver_caps->dwSize ? driver_caps->dwSize : sizeof(DDCAPS);
        memset(driver_caps, 0, sz);
        driver_caps->dwSize = sz;
        driver_caps->dwCaps = DDCAPS_OVERLAY | DDCAPS_OVERLAYSTRETCH | DDCAPS_OVERLAYFOURCC |
                              DDCAPS_BLT | DDCAPS_BLTSTRETCH | DDCAPS_BLTFOURCC;
        driver_caps->dwMaxVisibleOverlays = 1;
        driver_caps->dwCurrVisibleOverlays = 0;
        driver_caps->dwNumFourCCCodes = (DWORD)NUM_SUPPORTED_FOURCC;
        driver_caps->dwMinOverlayStretch = 1;
        driver_caps->dwMaxOverlayStretch = 20000;
        driver_caps->dwAlignBoundarySrc = 1;
        driver_caps->dwAlignSizeSrc = 1;
        driver_caps->dwAlignBoundaryDest = 1;
        driver_caps->dwAlignSizeDest = 1;
        driver_caps->ddsCaps.dwCaps = DDSCAPS_OVERLAY | DDSCAPS_PRIMARYSURFACE |
                                      DDSCAPS_VIDEOMEMORY | DDSCAPS_FLIP | DDSCAPS_COMPLEX;
    }
    if (hel_caps) {
        DWORD sz = hel_caps->dwSize ? hel_caps->dwSize : sizeof(DDCAPS);
        memset(hel_caps, 0, sz);
        hel_caps->dwSize = sz;
    }
    return DD_OK;
}

static HRESULT WINAPI dd7_GetFourCCCodes(IDirectDraw7 *This, LPDWORD num_codes, LPDWORD codes) {
    (void)This;
    if (!num_codes) return DDERR_INVALIDPARAMS;
    if (!codes) {
        *num_codes = (DWORD)NUM_SUPPORTED_FOURCC;
        return DD_OK;
    }
    DWORD count = *num_codes;
    if (count > (DWORD)NUM_SUPPORTED_FOURCC) count = (DWORD)NUM_SUPPORTED_FOURCC;
    memcpy(codes, g_supported_fourcc, count * sizeof(DWORD));
    *num_codes = count;
    return DD_OK;
}

static HRESULT WINAPI dd7_SetCooperativeLevel(IDirectDraw7 *This, HWND hwnd, DWORD flags) {
    (void)This; (void)hwnd; (void)flags;
    return DD_OK;
}

static IDirectDraw7Vtbl g_dd7_vtbl = {
    dd7_QueryInterface,
    dd7_AddRef,
    dd7_Release,
    (void *)dd7_stub0, /* Compact */
    (void *)dd7_stub3, /* CreateClipper */
    (void *)dd7_stub4, /* CreatePalette */
    dd7_CreateSurface,
    (void *)dd7_stub2, /* DuplicateSurface */
    (void *)dd7_stub4, /* EnumDisplayModes */
    (void *)dd7_stub4, /* EnumSurfaces */
    (void *)dd7_stub0, /* FlipToGDISurface */
    dd7_GetCaps,
    (void *)dd7_stub1, /* GetDisplayMode */
    dd7_GetFourCCCodes,
    (void *)dd7_stub1, /* GetGDISurface */
    (void *)dd7_stub1, /* GetMonitorFrequency */
    (void *)dd7_stub1, /* GetScanLine */
    (void *)dd7_stub1, /* GetVerticalBlankStatus */
    (void *)dd7_stub1, /* Initialize */
    (void *)dd7_stub0, /* RestoreDisplayMode */
    dd7_SetCooperativeLevel,
    (void *)dd7_stub5, /* SetDisplayMode */
    (void *)dd7_stub2, /* WaitForVerticalBlank */
    (void *)dd7_stub3, /* GetAvailableVidMem */
    (void *)dd7_stub2, /* GetSurfaceFromDC */
    (void *)dd7_stub0, /* RestoreAllSurfaces */
    (void *)dd7_stub0, /* TestCooperativeLevel */
    (void *)dd7_stub2, /* GetDeviceIdentifier */
    (void *)dd7_stub3, /* StartModeTest */
    (void *)dd7_stub2, /* EvaluateMode */
};

/* ---------------- Exported DLL entry points ---------------- */

HRESULT WINAPI DirectDrawCreate(GUID *lpGUID, LPDIRECTDRAW *lplpDD, IUnknown *pUnkOuter) {
    HMODULE m = load_sys_ddraw();
    if (!m) return DDERR_GENERIC;
    PFN_DirectDrawCreate fn = (PFN_DirectDrawCreate)(void *)GetProcAddress(m, "DirectDrawCreate");
    if (!fn) return DDERR_GENERIC;
    return fn(lpGUID, lplpDD, pUnkOuter);
}

HRESULT WINAPI DirectDrawCreateEx(GUID *lpGUID, LPVOID *lplpDD, REFIID iid, IUnknown *pUnkOuter) {
    (void)lpGUID; (void)iid; (void)pUnkOuter;
    if (!lplpDD) return DDERR_INVALIDPARAMS;
    FakeDD7 *d = (FakeDD7 *)calloc(1, sizeof(FakeDD7));
    if (!d) return E_OUTOFMEMORY;
    d->iface.lpVtbl = &g_dd7_vtbl;
    d->ref = 1;
    *lplpDD = &d->iface;
    shim_log("DirectDrawCreateEx -> FakeDD7");
    return DD_OK;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}
