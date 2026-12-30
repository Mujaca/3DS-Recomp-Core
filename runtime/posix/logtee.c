/* Logausgabe unter Linux/macOS, siehe ../platform/logtee.h: stdout und stderr
 * gehen in eine Pipe, ein Thread schreibt sie in die Logdatei und an das
 * urspruengliche Ziel weiter. */
#include "logtee.h"

#include <windows.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

static char g_path[MAX_PATH + 96];
static int g_file = -1, g_orig = -1;
static HANDLE g_thread;
static volatile int g_active;

static void put(int fd, const char *b, ssize_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, b, (size_t)n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        b += w;
        n -= w;
    }
}

static DWORD reader(LPVOID arg)
{
    int fd = (int)(intptr_t)arg;
    char b[4096];
    ssize_t n;
    while ((n = read(fd, b, sizeof(b))) > 0 || (n < 0 && errno == EINTR)) {
        if (n <= 0) continue;
        if (g_file >= 0) put(g_file, b, n);
        if (g_orig >= 0) put(g_orig, b, n);
    }
    return 0;
}

static int by_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void rotate(const char *dir)
{
    enum { MAXF = 512 };
    static char names[MAXF][256];
    DIR *d = opendir(dir);
    struct dirent *e;
    int n = 0, i;
    if (!d) return;
    while (n < MAXF && (e = readdir(d)) != NULL) {
        size_t k = strlen(e->d_name);
        if (strncmp(e->d_name, "port-", 5) == 0 && k > 4 && strcmp(e->d_name + k - 4, ".log") == 0)
            snprintf(names[n++], sizeof(names[0]), "%s", e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof(names[0]), by_name);
    for (i = 0; i + (LOG_KEEP - 1) < n; i++) {
        char p[MAX_PATH + 300];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        unlink(p);
    }
}

static void finish(DWORD ms)
{
    int nul;
    if (!g_active) return;
    g_active = 0;
    fflush(stdout);
    nul = open("/dev/null", O_WRONLY);
    dup2(nul, 1);
    dup2(nul, 2);
    close(nul);
    WaitForSingleObject(g_thread, ms);
}

static void at_exit(void) { finish(2000); }

static LONG on_crash(EXCEPTION_POINTERS *ep)
{
    static const char m[] = "\n[port] Absturz (unbehandelte Ausnahme) - Log endet hier\n";
    char b[128];
    int n = snprintf(b, sizeof(b), "[port] Signal/Code %08X, Adresse %p, rip %p\n", ep->ExceptionRecord->ExceptionCode,
                     (void *)ep->ExceptionRecord->ExceptionInformation[1], ep->ExceptionRecord->ExceptionAddress);
    if (g_active) {
        put(1, b, n);
        put(1, m, (ssize_t)sizeof(m) - 1);
        finish(500);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int log_init(void)
{
    char dir[MAX_PATH + 16], *s;
    SYSTEMTIME st;
    int p[2];
    if (!GetModuleFileNameA(NULL, dir, MAX_PATH) || (s = strrchr(dir, '\\')) == NULL) snprintf(dir, sizeof(dir), "logs");
    else snprintf(s, 16, "\\logs");
    for (s = dir; *s; s++) if (*s == '\\') *s = '/';
    CreateDirectoryA(dir, NULL);
    rotate(dir);
    GetLocalTime(&st);
    snprintf(g_path, sizeof(g_path), "%s/port-%04u%02u%02u-%02u%02u%02u-%lu.log", dir, st.wYear, st.wMonth,
             st.wDay, st.wHour, st.wMinute, st.wSecond, (unsigned long)GetCurrentProcessId());
    g_file = open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (g_file < 0) g_path[0] = 0;
    g_orig = fcntl(1, F_DUPFD_CLOEXEC, 3);
    if (pipe(p) != 0) return 0;
    fcntl(p[0], F_SETFD, FD_CLOEXEC);
    dup2(p[1], 1);
    dup2(p[1], 2);
    close(p[1]);
    g_thread = CreateThread(NULL, 0, reader, (LPVOID)(intptr_t)p[0], 0, NULL);
    g_active = 1;
    atexit(at_exit);
    SetUnhandledExceptionFilter(on_crash);
    return g_file >= 0;
}

void log_open_console(void) {}          /* aus einem Terminal gestartet, steht es dort */

const char *log_path(void) { return g_path; }
