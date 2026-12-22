/*
 * disc_setup.c -- the first start without the game's files: choose the disc.
 *
 * The program ships without the game, which the player supplies from their
 * own copy of the disc. scripts/build.py extracts it into game/ for somebody
 * building from source; a player given a finished build has only the
 * executable. So when no game files are found, this asks where they are:
 *
 *   - a disc image (an .iso): checked to be the disc the program was made
 *     from (the SHA-1 of its default.xbe, read before anything is written),
 *     and its files copied into the game folder beside the executable, with
 *     a progress window. The next start finds them there;
 *   - or a folder that already has them (one with default.xbe, or with a
 *     game folder holding it, such as the one scripts/build.py makes),
 *     checked the same way and handed back for main.c to remember in the
 *     settings file (game_dir). The next start looks there.
 *
 * The format is XDVDFS, as recompose's tools/xiso/xdvdfs.py reads it: a
 * descriptor at sector 32 of the game partition (which a full-disc dump puts
 * behind a video partition, so the known bases are tried), and directories
 * of 4-byte-aligned entries laid out sector by sector.
 *
 * default.xbe is written last, so a copy that is cancelled or fails leaves no
 * default.xbe and is offered again (and overwritten) at the next start.
 *
 * Windows only; elsewhere the caller's message about the game folder stands.
 */
#include "disc_setup.h"

#ifdef _WIN32

#define COBJMACROS
#include <windows.h>
#include <commdlg.h>
#include <shobjidl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define SECTOR      2048
#define ATTR_DIR    0x10
static const char k_magic[] = "MICROSOFT*XBOX*MEDIA";
static const unsigned long long k_bases[] = {
    0x00000000ull, 0x0000FD90ull, 0x00030600ull, 0x0FD90000ull, 0x18300000ull
};

typedef struct {
    HANDLE f;
    unsigned long long base;
    unsigned root_sector, root_size;
} Iso;

typedef struct {
    char name[256];
    unsigned sector, size;
    unsigned char attr;
} Entry;

/* ---- reading the image ---- */

static int iso_read(Iso *iso, unsigned long long off, void *buf, DWORD n)
{
    LARGE_INTEGER li;
    DWORD got = 0;

    li.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx(iso->f, li, NULL, FILE_BEGIN))
        return 0;
    return ReadFile(iso->f, buf, n, &got, NULL) && got == n;
}

static int iso_open(Iso *iso, const wchar_t *path)
{
    unsigned char desc[SECTOR];
    size_t i;

    iso->f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                         FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (iso->f == INVALID_HANDLE_VALUE)
        return 0;
    for (i = 0; i < sizeof k_bases / sizeof k_bases[0]; i++) {
        iso->base = k_bases[i];
        if (iso_read(iso, iso->base + 32ull * SECTOR, desc, SECTOR)
            && !memcmp(desc, k_magic, sizeof k_magic - 1)) {
            memcpy(&iso->root_sector, desc + 0x14, 4);
            memcpy(&iso->root_size, desc + 0x18, 4);
            return 1;
        }
    }
    CloseHandle(iso->f);
    iso->f = INVALID_HANDLE_VALUE;
    return 0;
}

/* A directory's entries (malloc'd, *count of them), or NULL. The same linear
 * per-sector walk as xdvdfs.py, which no bad tree link can cut short. */
static Entry *iso_dir(Iso *iso, unsigned sector, unsigned size, int *count)
{
    unsigned char *data;
    Entry *out = NULL;
    int n = 0, cap = 0;
    unsigned s;

    *count = 0;
    if (size == 0)
        return NULL;
    if (size > 64u << 20)
        return NULL;
    data = (unsigned char *)malloc(size);
    if (!data || !iso_read(iso, iso->base + (unsigned long long)sector * SECTOR, data, size)) {
        free(data);
        return NULL;
    }
    for (s = 0; s < size; s += SECTOR) {
        unsigned end = size - s < SECTOR ? size - s : SECTOR, off = 0;
        const unsigned char *c = data + s;

        while (off + 0x0E <= end) {
            unsigned short l, r;
            unsigned nlen, k;
            Entry e;

            memcpy(&l, c + off, 2);
            memcpy(&r, c + off + 2, 2);
            nlen = c[off + 0x0D];
            if ((l == 0xFFFF && r == 0xFFFF) || nlen == 0 || off + 0x0E + nlen > end)
                break;
            memcpy(&e.sector, c + off + 4, 4);
            memcpy(&e.size, c + off + 8, 4);
            e.attr = c[off + 0x0C];
            for (k = 0; k < nlen; k++)
                e.name[k] = (char)c[off + 0x0E + k];
            e.name[nlen] = '\0';
            if (n == cap) {
                Entry *grown;
                cap = cap ? cap * 2 : 32;
                grown = (Entry *)realloc(out, (size_t)cap * sizeof *out);
                if (!grown) {
                    free(out);
                    free(data);
                    return NULL;
                }
                out = grown;
            }
            out[n++] = e;
            off += (0x0E + nlen + 3) & ~3u;
        }
    }
    free(data);
    *count = n;
    return out;
}

/* A name that is safe as one path component: no separators, no "." or "..",
 * printable ASCII only. A disc that names a file otherwise is not copied. */
static int name_ok(const char *name)
{
    const char *p;

    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return 0;
    for (p = name; *p; p++)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7E || strchr("\\/:*?\"<>|", *p))
            return 0;
    return 1;
}

/* ---- the progress window ---- */

static HWND g_progress;
static unsigned long long g_done, g_total;
static wchar_t g_status[300];
static volatile int g_cancel;

static LRESULT CALLBACK progress_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLOSE:
        if (MessageBoxW(hwnd, L"Stop copying the game's files?\n\n"
                              L"You will be asked for the disc again next time.",
                        L"DDR Ultramix 4", MB_YESNO | MB_ICONQUESTION) == IDYES)
            g_cancel = 1;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc, bar, fill;
        HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HBRUSH frame = GetSysColorBrush(COLOR_BTNSHADOW);
        HBRUSH done = GetSysColorBrush(COLOR_HIGHLIGHT);

        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, GetSysColorBrush(COLOR_BTNFACE));
        SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
        {
            RECT text = { 16, 14, rc.right - 16, 50 };
            DrawTextW(dc, g_status, -1, &text, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);
        }
        SetRect(&bar, 16, 56, rc.right - 16, 78);
        FrameRect(dc, &bar, frame);
        fill = bar;
        InflateRect(&fill, -2, -2);
        if (g_total)
            fill.right = fill.left + (LONG)((double)(fill.right - fill.left) * (double)g_done / (double)g_total);
        else
            fill.right = fill.left;
        FillRect(dc, &fill, done);
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void progress_open(void)
{
    WNDCLASSW wc;
    RECT r = { 0, 0, 460, 96 };
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    int w, h;

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = progress_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"DDRDiscSetup";
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
    AdjustWindowRect(&r, style, FALSE);
    w = r.right - r.left;
    h = r.bottom - r.top;
    g_progress = CreateWindowW(wc.lpszClassName, L"DDR Ultramix 4 - copying the game's files", style,
                               (GetSystemMetrics(SM_CXSCREEN) - w) / 2,
                               (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h,
                               NULL, NULL, wc.hInstance, NULL);
    ShowWindow(g_progress, SW_SHOW);
    UpdateWindow(g_progress);
}

/* Redraws and handles the window's messages: called between chunks. */
static void progress_pump(const char *file)
{
    static DWORD last;
    MSG m;
    DWORD now = GetTickCount();

    if (file || now - last >= 50) {
        last = now;
        if (file)
            _snwprintf(g_status, sizeof g_status / sizeof g_status[0] - 1,
                       L"Copying %hs\n%llu of %llu MB", file,
                       g_done >> 20, g_total >> 20);
        else {
            wchar_t *nl = wcschr(g_status, L'\n');
            if (nl)
                _snwprintf(nl, (size_t)(g_status + sizeof g_status / sizeof g_status[0] - 1 - nl),
                           L"\n%llu of %llu MB", g_done >> 20, g_total >> 20);
        }
        InvalidateRect(g_progress, NULL, FALSE);
    }
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

/* ---- copying ---- */

static unsigned long long tree_bytes(Iso *iso, unsigned sector, unsigned size, int depth)
{
    unsigned long long total = 0;
    int n, i;
    Entry *e;

    if (depth > 32)
        return 0;
    e = iso_dir(iso, sector, size, &n);
    for (i = 0; i < n; i++)
        total += (e[i].attr & ATTR_DIR) ? tree_bytes(iso, e[i].sector, e[i].size, depth + 1)
                                       : e[i].size;
    free(e);
    return total;
}

static int copy_file(Iso *iso, const Entry *e, const wchar_t *dest, const char *shown)
{
    static unsigned char buf[1 << 20];
    HANDLE out;
    unsigned long long off = iso->base + (unsigned long long)e->sector * SECTOR;
    unsigned left = e->size;
    int ok = 1;

    out = CreateFileW(dest, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE)
        return 0;
    progress_pump(shown);
    while (left && ok && !g_cancel) {
        DWORD n = left < sizeof buf ? left : (DWORD)sizeof buf, wrote = 0;

        ok = iso_read(iso, off, buf, n) && WriteFile(out, buf, n, &wrote, NULL) && wrote == n;
        off += n;
        left -= n;
        g_done += n;
        progress_pump(NULL);
    }
    CloseHandle(out);
    if (!ok || g_cancel)
        DeleteFileW(dest);
    return ok && !g_cancel;
}

/* Copies a directory's tree into `dest`. At the root, default.xbe is left out
 * (*xbe gets its entry) to be written last. */
static int copy_tree(Iso *iso, unsigned sector, unsigned size, const wchar_t *dest,
                     const char *rel, int depth, Entry *xbe)
{
    int n, i, ok = 1;
    Entry *e;

    if (depth > 32)
        return 0;
    CreateDirectoryW(dest, NULL);
    e = iso_dir(iso, sector, size, &n);
    for (i = 0; i < n && ok && !g_cancel; i++) {
        wchar_t path[MAX_PATH * 2];
        char shown[MAX_PATH];

        if (!name_ok(e[i].name))
            continue;
        if (depth == 0 && xbe && !(e[i].attr & ATTR_DIR) && !_stricmp(e[i].name, "default.xbe")) {
            *xbe = e[i];
            continue;
        }
        _snwprintf(path, sizeof path / sizeof path[0] - 1, L"%ls\\%hs", dest, e[i].name);
        path[sizeof path / sizeof path[0] - 1] = 0;
        snprintf(shown, sizeof shown, "%s%s%s", rel, *rel ? "\\" : "", e[i].name);
        if (e[i].attr & ATTR_DIR)
            ok = copy_tree(iso, e[i].sector, e[i].size, path, shown, depth + 1, NULL);
        else
            ok = copy_file(iso, &e[i], path, shown);
    }
    free(e);
    return ok;
}

/* ---- checking the disc ---- */

static int sha1_hex(const unsigned char *data, unsigned size, char out[41])
{
    BCRYPT_ALG_HANDLE alg;
    unsigned char h[20];
    int i, ok;

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, NULL, 0) != 0)
        return 0;
    ok = BCryptHash(alg, NULL, 0, (PUCHAR)data, size, h, sizeof h) == 0;
    BCryptCloseAlgorithmProvider(alg, 0);
    for (i = 0; i < 20; i++)
        sprintf(out + 2 * i, "%02x", h[i]);
    return ok;
}

/* 1 the image is the disc, 0 it is not (a message has been shown), with
 * *xbe the root's default.xbe. */
static int iso_check(Iso *iso, const char *expect_sha1, Entry *xbe, const wchar_t *path)
{
    int n, i, found = 0;
    Entry *e = iso_dir(iso, iso->root_sector, iso->root_size, &n);
    unsigned char *data;
    char got[41] = "";
    wchar_t msg[700];

    for (i = 0; i < n; i++)
        if (!(e[i].attr & ATTR_DIR) && !_stricmp(e[i].name, "default.xbe")) {
            *xbe = e[i];
            found = 1;
        }
    free(e);
    if (found && xbe->size < (256u << 20) && (data = (unsigned char *)malloc(xbe->size)) != NULL) {
        if (iso_read(iso, iso->base + (unsigned long long)xbe->sector * SECTOR, data, xbe->size))
            sha1_hex(data, xbe->size, got);
        free(data);
    }
    if (found && !_stricmp(got, expect_sha1))
        return 1;
    _snwprintf(msg, sizeof msg / sizeof msg[0] - 1,
               L"%ls\n\nThis is not the disc this program was made from. "
               L"It needs Dance Dance Revolution Ultramix 4 (USA).\n\n%ls",
               path, found ? L"Its default.xbe is a different version."
                           : L"It has no default.xbe.");
    msg[sizeof msg / sizeof msg[0] - 1] = 0;
    fprintf(stderr, "[DISC] not this game's disc: %s (default.xbe SHA-1 %s)\n",
            found ? "different default.xbe" : "no default.xbe", got);
    MessageBoxW(NULL, msg, L"DDR Ultramix 4", MB_OK | MB_ICONWARNING);
    return 0;
}

static int pick_image(wchar_t *path, DWORD chars)
{
    OPENFILENAMEW ofn;

    memset(&ofn, 0, sizeof ofn);
    path[0] = 0;
    ofn.lStructSize = sizeof ofn;
    ofn.lpstrFilter = L"Xbox disc images (*.iso, *.xiso)\0*.iso;*.xiso\0All files\0*.*\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = chars;
    ofn.lpstrTitle = L"Choose your Dance Dance Revolution Ultramix 4 disc image";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) != 0;
}

/* The folder dialog (Vista's, through COM): 1 with the folder in path. */
static int pick_folder(wchar_t *path, DWORD chars)
{
    IFileOpenDialog *d = NULL;
    IShellItem *item = NULL;
    PWSTR got = NULL;
    DWORD opts = 0;
    int ok = 0;
    HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    if (SUCCEEDED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                                   &IID_IFileOpenDialog, (void **)&d))) {
        IFileOpenDialog_GetOptions(d, &opts);
        IFileOpenDialog_SetOptions(d, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        IFileOpenDialog_SetTitle(d, L"Choose the folder with the game's files (the one with default.xbe)");
        if (SUCCEEDED(IFileOpenDialog_Show(d, NULL)) &&
            SUCCEEDED(IFileOpenDialog_GetResult(d, &item))) {
            if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &got))) {
                if (wcslen(got) < chars) {
                    wcscpy(path, got);
                    ok = 1;
                }
                CoTaskMemFree(got);
            }
            IShellItem_Release(item);
        }
        IFileOpenDialog_Release(d);
    }
    if (SUCCEEDED(init))
        CoUninitialize();
    return ok;
}

/* 1 when dir, or a game folder inside it, holds this program's default.xbe
 * (its SHA-1 `expect_sha1`), with that folder in out; else 0 and the player
 * has been told why. */
static int folder_check(const wchar_t *dir, const char *expect_sha1, wchar_t *out, size_t out_chars)
{
    static const wchar_t *const subs[] = { L"", L"\\game" };
    wchar_t base[MAX_PATH], cand[MAX_PATH], xbe[MAX_PATH], msg[900];
    size_t len;
    int i, seen = 0;

    wcsncpy(base, dir, MAX_PATH - 1);
    base[MAX_PATH - 1] = 0;
    len = wcslen(base);
    if (len && base[len - 1] == L'\\')
        base[len - 1] = 0;                  /* a drive's root, C:\ */
    for (i = 0; i < 2; i++) {
        HANDLE f;
        DWORD size, got = 0;
        unsigned char *data;
        char sha[41] = "";

        _snwprintf(cand, MAX_PATH - 1, L"%ls%ls", base, subs[i]);
        cand[MAX_PATH - 1] = 0;
        _snwprintf(xbe, MAX_PATH - 1, L"%ls\\default.xbe", cand);
        xbe[MAX_PATH - 1] = 0;
        f = CreateFileW(xbe, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE)
            continue;
        seen = 1;
        size = GetFileSize(f, NULL);
        if (size != INVALID_FILE_SIZE && size < (256u << 20) &&
            (data = (unsigned char *)malloc(size ? size : 1)) != NULL) {
            if (ReadFile(f, data, size, &got, NULL) && got == size)
                sha1_hex(data, size, sha);
            free(data);
        }
        CloseHandle(f);
        if (!_stricmp(sha, expect_sha1)) {
            wcsncpy(out, cand, out_chars - 1);
            out[out_chars - 1] = 0;
            return 1;
        }
        fprintf(stderr, "[DISC] %ls: a different default.xbe (SHA-1 %s)\n", xbe, sha);
    }
    _snwprintf(msg, sizeof msg / sizeof msg[0] - 1,
               seen ? L"%ls\n\nThe default.xbe in this folder is not the one this program was made "
                      L"from. It needs Dance Dance Revolution Ultramix 4 (USA)."
                    : L"%ls\n\nThere is no default.xbe in this folder, or in a folder called \"game\" "
                      L"inside it. Choose the folder that holds the game's files.",
               dir);
    msg[sizeof msg / sizeof msg[0] - 1] = 0;
    MessageBoxW(NULL, msg, L"DDR Ultramix 4", MB_OK | MB_ICONWARNING);
    return 0;
}

/* ---- the first question: where are the files? ---- */

enum { SOURCE_CANCEL, SOURCE_IMAGE, SOURCE_FOLDER };
#define ID_FOLDER 102
static int g_choice;
static const wchar_t *g_choose_text;
static HFONT g_choose_font;
static RECT g_choose_text_rc;

static LRESULT CALLBACK choose_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_COMMAND:
        if (HIWORD(wp) == BN_CLICKED) {
            g_choice = LOWORD(wp) == IDOK ? SOURCE_IMAGE
                     : LOWORD(wp) == ID_FOLDER ? SOURCE_FOLDER : SOURCE_CANCEL;
            return 0;
        }
        break;
    case WM_CLOSE:
        g_choice = SOURCE_CANCEL;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc, text = g_choose_text_rc;

        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, GetSysColorBrush(COLOR_WINDOW));
        SelectObject(dc, g_choose_font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
        DrawTextW(dc, g_choose_text, -1, &text, DT_LEFT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* Asks whether the files come from a disc image or a folder: SOURCE_*.
 * Enter is the disc image, Esc or closing the window quits. */
static int choose_source(const wchar_t *dest)
{
    static const struct { int id; const wchar_t *label; int width; } k_buttons[] = {
        { IDOK,      L"Choose a disc image...", 170 },
        { ID_FOLDER, L"Choose a game folder...", 170 },
        { IDCANCEL,  L"Quit", 90 },
    };
    wchar_t text[1200];
    WNDCLASSW wc;
    NONCLIENTMETRICSW ncm;
    HWND hwnd;
    HDC dc;
    RECT r;
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    int client_w = 560, text_h, client_h, w, h, x, i;
    MSG m;
    wchar_t shown[80];
    size_t dl = wcslen(dest);

    /* A long folder has no spaces to wrap at: its middle is left out. */
    if (dl < sizeof shown / sizeof shown[0] - 1)
        wcscpy(shown, dest);
    else
        _snwprintf(shown, sizeof shown / sizeof shown[0] - 1, L"%.24ls...%ls", dest, dest + dl - 45);
    shown[sizeof shown / sizeof shown[0] - 1] = 0;

    _snwprintf(text, sizeof text / sizeof text[0] - 1,
               L"Welcome to Dance Dance Revolution Ultramix 4.\n\n"
               L"The game's own files are not included, and none were found next to this "
               L"program. Where are yours?\n\n"
               L"\x2022  A disc image (.iso) you made from your copy of the game. Its files are "
               L"copied to the folder below (about 2 GB):\n      %ls\n\n"
               L"\x2022  A folder that already has them: the one with default.xbe in it, such as "
               L"the game folder a build made. It is used where it is.\n\n"
               L"This is asked only once.", shown);
    text[sizeof text / sizeof text[0] - 1] = 0;
    g_choose_text = text;
    g_choice = -1;

    memset(&ncm, 0, sizeof ncm);
    ncm.cbSize = sizeof ncm;
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    g_choose_font = CreateFontIndirectW(&ncm.lfMessageFont);

    dc = GetDC(NULL);
    SelectObject(dc, g_choose_font);
    SetRect(&g_choose_text_rc, 20, 18, client_w - 20, 18);
    DrawTextW(dc, text, -1, &g_choose_text_rc, DT_LEFT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX | DT_CALCRECT);
    ReleaseDC(NULL, dc);
    text_h = g_choose_text_rc.bottom - g_choose_text_rc.top;
    g_choose_text_rc.right = client_w - 20;
    client_h = 18 + text_h + 22 + 30 + 16;

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = choose_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"DDRDiscChoose";
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
    SetRect(&r, 0, 0, client_w, client_h);
    AdjustWindowRect(&r, style, FALSE);
    w = r.right - r.left;
    h = r.bottom - r.top;
    hwnd = CreateWindowW(wc.lpszClassName, L"DDR Ultramix 4 - the game's files", style,
                         (GetSystemMetrics(SM_CXSCREEN) - w) / 2,
                         (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h,
                         NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        DeleteObject(g_choose_font);
        return SOURCE_CANCEL;
    }
    x = client_w - 20;
    for (i = (int)(sizeof k_buttons / sizeof k_buttons[0]) - 1; i >= 0; i--) {
        HWND b;
        x -= k_buttons[i].width;
        b = CreateWindowW(L"BUTTON", k_buttons[i].label,
                          WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                              (k_buttons[i].id == IDOK ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                          x, client_h - 16 - 30, k_buttons[i].width, 30, hwnd,
                          (HMENU)(INT_PTR)k_buttons[i].id, wc.hInstance, NULL);
        SendMessageW(b, WM_SETFONT, (WPARAM)g_choose_font, TRUE);
        if (k_buttons[i].id == IDOK)
            SetFocus(b);
        x -= 10;
    }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    while (g_choice < 0 && GetMessageW(&m, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    DestroyWindow(hwnd);
    DeleteObject(g_choose_font);
    g_choose_font = NULL;
    return g_choice < 0 ? SOURCE_CANCEL : g_choice;
}

/* A folder the player chose, as main.c's char paths spell it: 0 (and the
 * player told) when its name cannot be said in the ANSI code page. */
static int folder_to_ansi(const wchar_t *folder, char *out, size_t out_bytes)
{
    BOOL lossy = FALSE;

    if (out && out_bytes &&
        WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, folder, -1, out, (int)out_bytes,
                            NULL, &lossy) && !lossy)
        return 1;
    MessageBoxW(NULL, L"This folder's path has characters this program cannot open.\n\n"
                      L"Move the game's files to a folder whose path uses plain letters, "
                      L"or choose your disc image instead.",
                L"DDR Ultramix 4", MB_OK | MB_ICONWARNING);
    return 0;
}

int disc_setup_run(const char *dest_dir, const char *expect_sha1,
                   char *chosen_dir, size_t chosen_bytes)
{
    wchar_t dest[MAX_PATH], iso_path[MAX_PATH * 2], msg[800], folder[MAX_PATH], found[MAX_PATH];
    Iso iso;
    Entry xbe;
    int ok;

    if (!MultiByteToWideChar(CP_ACP, 0, dest_dir, -1, dest, MAX_PATH))
        return 0;

    /* RECOMP_DISC_FOLDER: a folder that has the files, taken without asking
     * (the test of this path), checked as the dialog's choice is. */
    if (GetEnvironmentVariableW(L"RECOMP_DISC_FOLDER", folder, MAX_PATH) - 1u < MAX_PATH - 1u) {
        if (!folder_check(folder, expect_sha1, found, MAX_PATH) ||
            !folder_to_ansi(found, chosen_dir, chosen_bytes))
            return 0;
        fprintf(stderr, "[DISC] using the game's files in %s\n", chosen_dir);
        return 2;
    }

    /* RECOMP_DISC_IMAGE: the image to copy, without asking (a scripted
     * setup, and the test of this). A wrong one is reported as below. */
    if (GetEnvironmentVariableW(L"RECOMP_DISC_IMAGE", iso_path, MAX_PATH * 2) - 1u < MAX_PATH * 2 - 1u) {
        if (!iso_open(&iso, iso_path)) {
            fprintf(stderr, "[DISC] RECOMP_DISC_IMAGE is not an Xbox disc image\n");
            return 0;
        }
        if (!iso_check(&iso, expect_sha1, &xbe, iso_path)) {
            CloseHandle(iso.f);
            return 0;
        }
        goto copy;
    }

    /* Cancelling a file or folder dialog comes back to the question. */
    for (;;) {
        int source = choose_source(dest);

        if (source == SOURCE_CANCEL)
            return 0;
        if (source == SOURCE_FOLDER) {
            if (!pick_folder(folder, MAX_PATH) ||
                !folder_check(folder, expect_sha1, found, MAX_PATH) ||
                !folder_to_ansi(found, chosen_dir, chosen_bytes))
                continue;
            fprintf(stderr, "[DISC] using the game's files in %s\n", chosen_dir);
            return 2;
        }
        if (!pick_image(iso_path, sizeof iso_path / sizeof iso_path[0]))
            continue;
        if (!iso_open(&iso, iso_path)) {
            MessageBoxW(NULL, L"That file is not an Xbox disc image.", L"DDR Ultramix 4",
                        MB_OK | MB_ICONWARNING);
            continue;
        }
        if (iso_check(&iso, expect_sha1, &xbe, iso_path))
            break;
        CloseHandle(iso.f);
    }
copy:
    fprintf(stderr, "[DISC] %ls is the disc; copying it into %s\n", iso_path, dest_dir);

    g_cancel = 0;
    g_done = 0;
    g_total = tree_bytes(&iso, iso.root_sector, iso.root_size, 0);
    wcscpy(g_status, L"Reading the disc\n");
    progress_open();
    {
        Entry root_xbe;
        wchar_t xbe_path[MAX_PATH * 2];

        memset(&root_xbe, 0, sizeof root_xbe);
        ok = copy_tree(&iso, iso.root_sector, iso.root_size, dest, "", 0, &root_xbe);
        _snwprintf(xbe_path, sizeof xbe_path / sizeof xbe_path[0] - 1, L"%ls\\default.xbe", dest);
        xbe_path[sizeof xbe_path / sizeof xbe_path[0] - 1] = 0;
        if (ok && !g_cancel)
            ok = copy_file(&iso, &xbe, xbe_path, "default.xbe");
    }
    DestroyWindow(g_progress);
    g_progress = NULL;
    CloseHandle(iso.f);

    if (g_cancel) {
        fprintf(stderr, "[DISC] cancelled\n");
        return 0;
    }
    if (!ok) {
        _snwprintf(msg, sizeof msg / sizeof msg[0] - 1,
                   L"Could not copy the game's files to\n%ls\n\n"
                   L"Check there is enough free space and that the folder can be written to.",
                   dest);
        msg[sizeof msg / sizeof msg[0] - 1] = 0;
        MessageBoxW(NULL, msg, L"DDR Ultramix 4", MB_OK | MB_ICONERROR);
        fprintf(stderr, "[DISC] copy failed\n");
        return 0;
    }
    fprintf(stderr, "[DISC] done: %llu MB\n", g_done >> 20);
    return 1;
}

#else

int disc_setup_run(const char *dest_dir, const char *expect_sha1,
                   char *chosen_dir, size_t chosen_bytes)
{
    (void)dest_dir;
    (void)expect_sha1;
    (void)chosen_dir;
    (void)chosen_bytes;
    return 0;
}

#endif
