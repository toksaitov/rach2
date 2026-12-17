/* window: a small Windows program that shows a Direct3D 9 triangle in a
 * window of its own and checks it, for rach2-game's proof (Readme.md). */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The side of the square drawn and read back, in pixels. */
#define SIDE 64

/* A pre-transformed vertex: screen position and one colour. */
struct vtx {
    float x, y, z, rhw;
    DWORD c;
};

/** Stop with status 1 on a failed call, naming WHAT and its HRESULT. */
static void check(HRESULT hr, const char *what)
{
    if (FAILED(hr)) {
        printf("window: %s: hr=0x%08lx\n", what, (unsigned long)hr);
        exit(1);
    }
}

/** Dispatch the thread's queued messages. */
static void pump(void)
{
    MSG msg;

    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

/**
 * Usage: window.exe [SECONDS [OUTPUT]]. Open a titled window, draw red, green
 * and blue corners of a triangle over a navy clear into a render target of
 * SIDE pixels with Direct3D 9, read it back, and print the adapter and
 * "window: draw OK" when the corner is navy and the centre covered, or
 * "window: draw WRONG". Then show the frame in the window for SECONDS, 20 by
 * default, or until the window is closed. OUTPUT names a file for the lines
 * in place of standard output. Returns 0 when the draw is right, 1 when a
 * call fails and 2 when the draw is wrong.
 */
int main(int argc, char **argv)
{
    struct vtx tri[3] = {
        {0.0f, (float)SIDE, 0.5f, 1.0f, 0xffff0000},
        {SIDE / 2.0f, 0.0f, 0.5f, 1.0f, 0xff00ff00},
        {(float)SIDE, (float)SIDE, 0.5f, 1.0f, 0xff0000ff},
    };
    D3DADAPTER_IDENTIFIER9 id;
    D3DPRESENT_PARAMETERS pp;
    IDirect3DDevice9 *dev = NULL;
    IDirect3DSurface9 *rt, *sys, *back;
    IDirect3D9 *d3d;
    D3DLOCKED_RECT lr;
    const unsigned char *centre, *corner;
    WNDCLASSA wc;
    DWORD end;
    HWND w;
    int seconds, ok;

    seconds = argc > 1 ? atoi(argv[1]) : 20;
    if (argc > 2 && freopen(argv[2], "w", stdout) == NULL)
        return 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.lpszClassName = "rach2-window";
    if (!RegisterClassA(&wc))
        return 1;
    w = CreateWindowA("rach2-window", "Rach2 window", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100,
                      336, 359, NULL, NULL, wc.hInstance, NULL);
    if (w == NULL) {
        printf("window: no window\n");
        return 1;
    }
    pump();
    d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (d3d == NULL) {
        printf("window: Direct3DCreate9 failed\n");
        return 1;
    }
    check(IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &id), "GetAdapterIdentifier");
    printf("window: adapter: %s\n", id.Description);
    memset(&pp, 0, sizeof pp);
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = pp.BackBufferHeight = SIDE;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.hDeviceWindow = w;
    check(IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, w,
                                  D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev),
          "CreateDevice");
    check(IDirect3DDevice9_CreateRenderTarget(dev, SIDE, SIDE, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE,
                                              0, FALSE, &rt, NULL),
          "CreateRenderTarget");
    check(IDirect3DDevice9_SetRenderTarget(dev, 0, rt), "SetRenderTarget");
    check(IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE), "SetRenderState");
    check(IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE), "SetRenderState");
    check(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_FALSE), "SetRenderState");
    check(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff000080, 1.0f, 0), "Clear");
    check(IDirect3DDevice9_BeginScene(dev), "BeginScene");
    check(IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE), "SetFVF");
    check(IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, tri, sizeof tri[0]),
          "DrawPrimitiveUP");
    check(IDirect3DDevice9_EndScene(dev), "EndScene");
    check(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, SIDE, SIDE, D3DFMT_A8R8G8B8,
                                                       D3DPOOL_SYSTEMMEM, &sys, NULL),
          "CreateOffscreenPlainSurface");
    check(IDirect3DDevice9_GetRenderTargetData(dev, rt, sys), "GetRenderTargetData");
    check(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY), "LockRect");
    /* A8R8G8B8 is stored B, G, R, A. Half intensity is 127 or 128. */
    corner = (const unsigned char *)lr.pBits + 2 * (size_t)lr.Pitch + 2 * 4;
    centre = (const unsigned char *)lr.pBits + (SIDE / 2) * (size_t)lr.Pitch + (SIDE / 2) * 4;
    ok = corner[2] == 0 && corner[1] == 0 && (corner[0] == 127 || corner[0] == 128) &&
         corner[3] == 255 && centre[3] == 255 && (centre[2] | centre[1]) != 0;
    printf("window: centre %d %d %d corner %d %d %d\n", centre[2], centre[1], centre[0], corner[2],
           corner[1], corner[0]);
    IDirect3DSurface9_UnlockRect(sys);
    printf("window: draw %s\n", ok ? "OK" : "WRONG");
    check(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back),
          "GetBackBuffer");
    end = GetTickCount() + (DWORD)seconds * 1000;
    while ((LONG)(end - GetTickCount()) > 0 && IsWindow(w)) {
        check(IDirect3DDevice9_StretchRect(dev, rt, NULL, back, NULL, D3DTEXF_NONE),
              "StretchRect");
        IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
        pump();
        Sleep(50);
    }
    IDirect3DSurface9_Release(back);
    IDirect3DSurface9_Release(sys);
    IDirect3DSurface9_Release(rt);
    IDirect3DDevice9_Release(dev);
    IDirect3D9_Release(d3d);
    if (IsWindow(w))
        DestroyWindow(w);
    return ok ? 0 : 2;
}
