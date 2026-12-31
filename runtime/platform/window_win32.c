/* Fenster, Maus, Tastatur, Zwischenablage und Gamepad ueber Win32, siehe
 * window_host.h. */
#include "window_host.h"

#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    HWND hwnd;
    HDC back_dc;                      /* Doppelpufferung, siehe host_draw */
    HBITMAP back_bmp, back_old;
    int back_w, back_h;
    LONG windowed_style;
    RECT windowed_rect;
} HostWin;

static HostWin g_win[2];

static HostWin *slot_of(void *hwnd) {
    int i;
    for (i = 0; i < 2; i++)
        if (g_win[i].hwnd == (HWND)hwnd) return &g_win[i];
    return NULL;
}

/* ---- XInput (optional, per LoadLibrary; kein harter Link) ---- */
typedef struct {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
} XInGamepad;

typedef struct {
    DWORD dwPacketNumber;
    XInGamepad Gamepad;
} XInState;

typedef DWORD(WINAPI *XInputGetStateFn)(DWORD, XInState *);

static XInputGetStateFn g_xinput_get = NULL;
static int g_xinput_tried = 0;

static void xinput_init(void) {
    static const char *dlls[] = {"xinput1_4.dll", "xinput1_3.dll",
                                 "xinput9_1_0.dll"};
    size_t i;
    if (g_xinput_tried) return;
    g_xinput_tried = 1;
    for (i = 0; i < sizeof(dlls) / sizeof(dlls[0]); i++) {
        HMODULE h = LoadLibraryA(dlls[i]);
        if (h != NULL) {
            g_xinput_get = (XInputGetStateFn)(void *)GetProcAddress(
                h, "XInputGetState");
            if (g_xinput_get != NULL) return;
        }
    }
}

/* Fuellt out mit dem Gamepad-Zustand; Rueckgabe 1 = verbunden. Tasten werden
 * ODER-verknuepft, der linke Stick ersetzt das Tastatur-Circle-Pad, sobald er
 * die XInput-Deadzone (7849) verlaesst. */
int host_gamepad(WinInput *out) {
    int idx;
    if (g_xinput_get == NULL) return 0;
    for (idx = 0; idx < 4; idx++) {
        XInState st;
        memset(&st, 0, sizeof(st));
        if (g_xinput_get((DWORD)idx, &st) == 0) {
            WORD b = st.Gamepad.wButtons;
            if (b & 0x1000) out->a = 1;
            if (b & 0x2000) out->b = 1;
            if (b & 0x4000) out->x = 1;
            if (b & 0x8000) out->y = 1;
            if (b & 0x0100) out->l = 1;
            if (b & 0x0200) out->r = 1;
            if (b & 0x0010) out->start = 1;
            if (b & 0x0020) out->select = 1;
            if (b & 0x0001) out->up = 1;
            if (b & 0x0002) out->down = 1;
            if (b & 0x0004) out->left = 1;
            if (b & 0x0008) out->right = 1;
            if (b & 0x0080) out->menu = 1;
            if (b & 0x0040) out->touch_view = 1;
            {
                long lx = st.Gamepad.sThumbLX;
                long ly = st.Gamepad.sThumbLY;
                if (lx * lx + ly * ly > 7849L * 7849L) {
                    if (lx > 32767) lx = 32767;
                    if (lx < -32767) lx = -32767;
                    if (ly > 32767) ly = 32767;
                    if (ly < -32767) ly = -32767;
                    out->circle_x = (int16_t)lround((double)lx * 0x9A / 32767.0);
                    out->circle_y = (int16_t)lround((double)ly * 0x9A / 32767.0);
                }
            }
            return 1;
        }
    }
    return 0;
}

/* Hintergrundpuffer (Doppelpufferung). Frueher wurde direkt ins Fenster
 * gezeichnet: erst der ganze Client-Bereich schwarz (FillRect), dann das Bild
 * (StretchDIBits), dann der Statustext - 60-mal pro Sekunde. Der kurz
 * sichtbare schwarze/teilgezeichnete Zwischenstand war das Flackern im
 * Fenster (M13); Screenshots zeigten es nicht, weil sie den Bildpuffer vor
 * der Fensterausgabe lesen. Jetzt wird alles in einen Speicher-DC gezeichnet
 * und mit einem einzigen BitBlt uebertragen. */
static HDC back_buffer(HostWin *p, HDC dc, int w, int h) {
    if (w <= 0 || h <= 0) return NULL;
    if (p->back_dc && p->back_w == w && p->back_h == h) return p->back_dc;
    if (p->back_dc) {
        SelectObject(p->back_dc, p->back_old);
        DeleteObject(p->back_bmp);
        DeleteDC(p->back_dc);
        p->back_dc = NULL;
    }
    p->back_dc = CreateCompatibleDC(dc);
    if (!p->back_dc) return NULL;
    p->back_bmp = CreateCompatibleBitmap(dc, w, h);
    if (!p->back_bmp) {
        DeleteDC(p->back_dc);
        p->back_dc = NULL;
        return NULL;
    }
    p->back_old = (HBITMAP)SelectObject(p->back_dc, p->back_bmp);
    p->back_w = w;
    p->back_h = h;
    return p->back_dc;
}

static void back_buffer_free(HostWin *p) {
    if (p->back_dc) {
        SelectObject(p->back_dc, p->back_old);
        DeleteObject(p->back_bmp);
        DeleteDC(p->back_dc);
        p->back_dc = NULL;
    }
}

static void draw_into(HDC dc, const RECT *rc, const uint8_t *canvas, int cw, const WinView *views,
                      int nviews, const char *const *lines, int n) {
    FillRect(dc, rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
    for (int k = 0; canvas && k < nviews; k++) {
        const WinView *v = &views[k];
        BITMAPINFO bi;
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = cw;            /* Zeilenlaenge des ganzen Kanvas */
        bi.bmiHeader.biHeight = -v->src_h;    /* top-down, ab Zeile src_y */
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        /* Verkleinern: HALFTONE mittelt (sonst fehlen ganze Zeilen, Text
           zerfaellt); Vergroessern: naechster Nachbar (scharf, billig). */
        if (v->vp.scale < 1.0) {
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, NULL);
        } else {
            SetStretchBltMode(dc, COLORONCOLOR);
        }
        /* Quelle ab Zeile src_y als eigenes top-down-Bitmap (Hoehe src_h):
           vermeidet die Y-Ursprungs-Mehrdeutigkeit von StretchDIBits bei
           top-down-DIBs. */
        {
            HDC to = dc, tmp = NULL;
            HBITMAP bm = NULL;
            HGDIOBJ old = NULL;
            int x = v->vp.x, y = v->vp.y, w = v->vp.width, h = v->vp.height;
            if (v->alpha < 1.0f && (tmp = CreateCompatibleDC(dc)) != NULL) {
                if ((bm = CreateCompatibleBitmap(dc, w, h)) != NULL) {
                    old = SelectObject(tmp, bm);
                    SetStretchBltMode(tmp, GetStretchBltMode(dc));
                    to = tmp;
                    x = y = 0;
                }
            }
            StretchDIBits(to, x, y, w, h, v->src_x, 0, v->src_w, v->src_h,
                          canvas + (size_t)v->src_y * cw * 4, &bi, DIB_RGB_COLORS, SRCCOPY);
            if (to == tmp && tmp != NULL) {
                BLENDFUNCTION bf = {AC_SRC_OVER, 0, 0, 0};
                bf.SourceConstantAlpha = (BYTE)(v->alpha * 255.0f + 0.5f);
                GdiAlphaBlend(dc, v->vp.x, v->vp.y, w, h, tmp, 0, 0, w, h, bf);
                SelectObject(tmp, old);
            }
            if (bm != NULL) DeleteObject(bm);
            if (tmp != NULL) DeleteDC(tmp);
        }
        if (v->frame) {
            RECT fr = {v->vp.x - 1, v->vp.y - 1, v->vp.x + v->vp.width + 1,
                       v->vp.y + v->vp.height + 1};
            FrameRect(dc, &fr, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
    }
    {
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(0, 0, 0));          /* Schatten */
        for (int i = 0; i < n; i++)
            TextOutA(dc, 9, 9 + i * 16, lines[i], (int)strlen(lines[i]));
        SetTextColor(dc, RGB(255, 255, 255));
        for (int i = 0; i < n; i++)
            TextOutA(dc, 8, 8 + i * 16, lines[i], (int)strlen(lines[i]));
    }
}

static HDC g_paint_dc;                 /* waehrend WM_PAINT */

void host_draw(void *hwnd, const uint8_t *canvas, int w, const WinView *views, int nviews,
               const char *const *lines, int nlines) {
    HostWin *p = slot_of(hwnd);
    RECT rc;
    HDC dc = g_paint_dc, bdc;
    if (p == NULL || dc == NULL) return;
    GetClientRect(p->hwnd, &rc);
    bdc = back_buffer(p, dc, rc.right, rc.bottom);
    draw_into(bdc ? bdc : dc, &rc, canvas, w, views, nviews, lines, nlines);
    if (bdc) BitBlt(dc, 0, 0, rc.right, rc.bottom, bdc, 0, 0, SRCCOPY);
}

void host_cursor(int mode) {
    if (mode == 1) SetCursor(NULL);
    else SetCursor(LoadCursorA(NULL, (LPCSTR)(mode == 2 ? IDC_CROSS : IDC_ARROW)));
}

void *host_pointer(int *x, int *y) {
    POINT pt;
    HWND h;
    RECT rc;
    if (!GetCursorPos(&pt)) return NULL;
    h = WindowFromPoint(pt);
    if (h == NULL || slot_of(h) == NULL) return NULL;
    ScreenToClient(h, &pt);
    GetClientRect(h, &rc);
    if (pt.x < rc.left || pt.y < rc.top || pt.x >= rc.right || pt.y >= rc.bottom) return NULL;
    *x = pt.x;
    *y = pt.y;
    return h;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    const int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);
    switch (msg) {
        case WM_DESTROY:
            /* Beim Wechsel der Anordnung faellt ein Fenster weg, das kein
               Pane mehr ist: das beendet das Spiel nicht. */
            if (win_is_pane(hwnd)) PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            win_on_size(hwnd);
            return 0;
        case WM_CHAR:
            win_on_char((int)wp);
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            win_on_key(hwnd, (int)wp, 1, (lp & (1l << 30)) != 0);
            return 0;
        case WM_KEYUP:
        case WM_SYSKEYUP:
            win_on_key(hwnd, (int)wp, 0, 0);
            return 0;
        case WM_KILLFOCUS:
            win_on_blur((void *)wp);
            return 0;
        case WM_MOUSEMOVE:
            win_on_mouse(hwnd, mx, my, -1);
            return 0;
        case WM_LBUTTONDOWN:
            win_on_mouse(hwnd, mx, my, 1);
            SetCapture(hwnd);
            return 0;
        case WM_LBUTTONUP:
            win_on_mouse(hwnd, mx, my, 0);
            ReleaseCapture();
            return 0;
        case WM_SETCURSOR:
            /* Lua-Mods (host.set_cursor): nur ueber dem Clientbereich der
             * Spielfenster; Rahmen/Titel behalten den Systemzeiger. */
            if (LOWORD(lp) == HTCLIENT && win_cursor_mode() != 0 && win_is_pane(hwnd)) {
                host_cursor(win_cursor_mode());
                return TRUE;
            }
            return DefWindowProcA(hwnd, msg, wp, lp);
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            g_paint_dc = BeginPaint(hwnd, &ps);
            win_on_paint(hwnd);
            g_paint_dc = NULL;
            EndPaint(hwnd, &ps);
            return 0;
        }
        default:
            return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

int host_init(const char *title) {
    WNDCLASSEXA wc;
    (void)title;
    xinput_init();
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "CtrPortWindow";
    /* Symbol des Spiels (tools/icon.py); fehlt es, bleibt das von Windows. */
    wc.hIcon = (HICON)LoadImageA(wc.hInstance, (LPCSTR)1, IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED);
    wc.hIconSm = (HICON)LoadImageA(wc.hInstance, (LPCSTR)1, IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);
    return RegisterClassExA(&wc) != 0;
}

void *host_create(const char *title, int placed, int x, int y, int cw, int ch, int no_activate) {
    HostWin *p = slot_of(NULL);
    HWND h;
    int ww, wh;
    if (p == NULL) return NULL;
    host_outer_size(NULL, cw, ch, &ww, &wh);
    h = CreateWindowA("CtrPortWindow", title,
                      WS_OVERLAPPEDWINDOW | (no_activate ? 0 : WS_VISIBLE),
                      placed ? x : CW_USEDEFAULT, placed ? y : CW_USEDEFAULT, ww, wh,
                      NULL, NULL, GetModuleHandleA(NULL), NULL);
    if (h == NULL) return NULL;
    p->hwnd = h;
    if (no_activate) {          /* Testlauf: niemanden stoeren, hinter alle Fenster */
        ShowWindow(h, SW_SHOWNOACTIVATE);
        SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return h;
}

void host_destroy(void *hwnd) {
    HostWin *p = slot_of(hwnd);
    if (p != NULL) {
        back_buffer_free(p);
        memset(p, 0, sizeof(*p));
    }
    DestroyWindow((HWND)hwnd);
}

void host_client_size(void *hwnd, int *w, int *h) {
    RECT rc = {0, 0, 0, 0};
    GetClientRect((HWND)hwnd, &rc);
    *w = rc.right;
    *h = rc.bottom;
}

void host_outer_size(void *hwnd, int cw, int ch, int *ww, int *wh) {
    RECT rc = {0, 0, 0, 0};
    (void)hwnd;
    rc.right = cw;
    rc.bottom = ch;
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    *ww = rc.right - rc.left;
    *wh = rc.bottom - rc.top;
}

static void to_host(HostRect *out, const RECT *r) {
    out->left = r->left;
    out->top = r->top;
    out->right = r->right;
    out->bottom = r->bottom;
}

void host_outer_rect(void *hwnd, HostRect *r) {
    RECT rc = {0, 0, 0, 0};
    GetWindowRect((HWND)hwnd, &rc);
    to_host(r, &rc);
}

void host_restore(void *hwnd) {
    if (IsZoomed((HWND)hwnd)) ShowWindow((HWND)hwnd, SW_SHOWNOACTIVATE);
}

void host_work_area(void *hwnd, HostRect *r) {
    MONITORINFO mi;
    RECT work;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    SetRect(&work, 0, 0, 1280, 720);
    if (GetMonitorInfoA(MonitorFromWindow((HWND)hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) work = mi.rcWork;
    to_host(r, &work);
}

void host_move(void *hwnd, int x, int y, int ww, int wh) {
    SetWindowPos((HWND)hwnd, NULL, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
}

int host_fullscreen(void *handle, int on) {
    HWND hwnd = (HWND)handle;
    HostWin *p = slot_of(handle);
    if (p == NULL) return 0;
    if (on) {
        MONITORINFO mi;
        HMONITOR mon;
        p->windowed_style = GetWindowLongA(hwnd, GWL_STYLE);
        GetWindowRect(hwnd, &p->windowed_rect);
        mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
        memset(&mi, 0, sizeof(mi));
        mi.cbSize = sizeof(mi);
        if (mon == NULL || !GetMonitorInfoA(mon, &mi)) return 0;
        SetWindowLongA(hwnd, GWL_STYLE,
                       (p->windowed_style & ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX |
                                              WS_MAXIMIZEBOX | WS_SYSMENU)) | WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongA(hwnd, GWL_STYLE, p->windowed_style);
        SetWindowPos(hwnd, HWND_TOP, p->windowed_rect.left, p->windowed_rect.top,
                     p->windowed_rect.right - p->windowed_rect.left,
                     p->windowed_rect.bottom - p->windowed_rect.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    return 1;
}

void host_title(void *hwnd, const char *title) { SetWindowTextA((HWND)hwnd, title); }
void host_raise(void *hwnd) { SetForegroundWindow((HWND)hwnd); }
int host_focused(void *hwnd) { return hwnd != NULL && GetForegroundWindow() == (HWND)hwnd; }

int host_pump(void) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return 0;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 1;
}

void host_repaint(void *hwnd) {
    InvalidateRect((HWND)hwnd, NULL, FALSE);
    UpdateWindow((HWND)hwnd);
}

void win_clipboard_set(const char *s)
{
    size_t n = strlen(s) + 1;
    HGLOBAL h;
    if (!OpenClipboard(NULL)) return;
    EmptyClipboard();
    h = GlobalAlloc(GMEM_MOVEABLE, n);
    if (h != NULL) {
        void *p = GlobalLock(h);
        if (p != NULL) memcpy(p, s, n);
        GlobalUnlock(h);
        if (p == NULL || SetClipboardData(CF_TEXT, h) == NULL) GlobalFree(h);
    }
    CloseClipboard();
}

int win_clipboard_get(char *out, size_t n)
{
    HANDLE h;
    int ok = 0;
    if (n == 0 || !OpenClipboard(NULL)) return 0;
    h = GetClipboardData(CF_TEXT);
    if (h != NULL) {
        const char *p = GlobalLock(h);
        size_t size = GlobalSize(h), i;
        if (p != NULL) {
            for (i = 0; i < size && i + 1 < n && p[i]; i++) out[i] = p[i];
            out[i] = 0;
            GlobalUnlock(h);
            ok = 1;
        }
    }
    CloseClipboard();
    return ok;
}

int win_start_again(void)
{
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 4];
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    swprintf(cmd, MAX_PATH + 4, L"\"%ls\"", exe);
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}
