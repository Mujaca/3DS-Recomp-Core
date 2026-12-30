/* Umsetzung von include/windows.h auf POSIX, siehe docs/LINUX.md. */
#define _GNU_SOURCE
#define POSIX_NO_REMAP
#include <windows.h>

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <time.h>
#include <unistd.h>

#define NS 1000000000ll

static __thread DWORD t_err;

DWORD GetLastError(void) { return t_err; }

static int64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * NS + t.tv_nsec;
}

static struct timespec ts_of(int64_t ns)
{
    struct timespec t;
    t.tv_sec = (time_t)(ns / NS);
    t.tv_nsec = (long)(ns % NS);
    return t;
}

/* Warten bis zum Zeitpunkt end (CLOCK_MONOTONIC); 0 = abgelaufen */
static int cond_until(pthread_cond_t *c, pthread_mutex_t *m, int64_t end)
{
#if defined(__APPLE__)
    int64_t left = end - now_ns();
    struct timespec t;
    if (left <= 0) return 0;
    t = ts_of(left);
    return pthread_cond_timedwait_relative_np(c, m, &t) != ETIMEDOUT;
#elif !defined(__GLIBC__)            /* musl kennt nur die Uhrzeit */
    int64_t left = end - now_ns();
    struct timespec t;
    if (left <= 0) return 0;
    clock_gettime(CLOCK_REALTIME, &t);
    t = ts_of((int64_t)t.tv_sec * NS + t.tv_nsec + left);
    return pthread_cond_timedwait(c, m, &t) != ETIMEDOUT;
#else
    struct timespec t = ts_of(end);
    return pthread_cond_clockwait(c, m, CLOCK_MONOTONIC, &t) != ETIMEDOUT;
#endif
}

void InitializeCriticalSection(CRITICAL_SECTION *cs)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(cs, &a);
    pthread_mutexattr_destroy(&a);
}

BOOL SleepConditionVariableSRW(CONDITION_VARIABLE *c, SRWLOCK *l, DWORD ms, ULONG flags)
{
    (void)flags;
    if (ms == INFINITE) return pthread_cond_wait(c, l) == 0;
    return cond_until(c, l, now_ns() + (int64_t)ms * 1000000);
}

/* ---- Objekte, auf die gewartet wird ----
 * Jedes hat Mutex und Bedingung. Wer auf mehrere wartet, haengt sich mit
 * einem Waiter an alle. */
enum { K_EVENT = 1, K_THREAD, K_TIMER, K_SECTION, K_LOCKFILE, K_FIND };

typedef struct Waiter {
    pthread_mutex_t m;
    pthread_cond_t c;
    int woken;
} Waiter;

#define MAX_WAITERS 4

typedef struct Obj {
    int kind, manual, refs;
    pthread_mutex_t m;
    pthread_cond_t c;
    int set;
    int64_t due;                /* Zeitgeber: Zeitpunkt, 0 = aus */
    Waiter *w[MAX_WAITERS];
    pthread_t thread;
    LPTHREAD_START_ROUTINE fn;
    LPVOID arg;
    pid_t tid;
    int fd;
    DIR *dir;
    char path[MAX_PATH];
} Obj;

static Obj *obj_new(int kind, int manual)
{
    Obj *o = (Obj *)calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->kind = kind;
    o->manual = manual;
    o->refs = 1;
    o->fd = -1;
    pthread_mutex_init(&o->m, NULL);
    pthread_cond_init(&o->c, NULL);
    return o;
}

static void obj_drop(Obj *o)
{
    if (InterlockedDecrement(&o->refs) != 0) return;
    if (o->fd >= 0) close(o->fd);
    if (o->dir) closedir(o->dir);
    pthread_mutex_destroy(&o->m);
    pthread_cond_destroy(&o->c);
    free(o);
}

BOOL CloseHandle(HANDLE h)
{
    if (h == NULL || h == INVALID_HANDLE_VALUE || h == GetCurrentProcess() || h == GetCurrentThread()) return FALSE;
    obj_drop((Obj *)h);
    return TRUE;
}

static void obj_wake(Obj *o)            /* o->m gehalten */
{
    int i;
    if (o->manual) pthread_cond_broadcast(&o->c);
    else pthread_cond_signal(&o->c);
    for (i = 0; i < MAX_WAITERS; i++) {
        Waiter *w = o->w[i];
        if (!w) continue;
        pthread_mutex_lock(&w->m);
        w->woken = 1;
        pthread_cond_signal(&w->c);
        pthread_mutex_unlock(&w->m);
    }
}

HANDLE CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL set, LPCWSTR name)
{
    Obj *o = obj_new(K_EVENT, manual);
    (void)sa; (void)name;
    if (o) o->set = set != 0;
    return o;
}

BOOL SetEvent(HANDLE h)
{
    Obj *o = (Obj *)h;
    if (!o) return FALSE;
    pthread_mutex_lock(&o->m);
    if (!o->set) {
        o->set = 1;
        obj_wake(o);
    }
    pthread_mutex_unlock(&o->m);
    return TRUE;
}

BOOL ResetEvent(HANDLE h)
{
    Obj *o = (Obj *)h;
    if (!o) return FALSE;
    pthread_mutex_lock(&o->m);
    o->set = 0;
    pthread_mutex_unlock(&o->m);
    return TRUE;
}

HANDLE CreateWaitableTimerW(LPSECURITY_ATTRIBUTES sa, BOOL manual, LPCWSTR name)
{
    (void)sa; (void)name;
    return obj_new(K_TIMER, manual);
}

BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, void *fn, void *arg, BOOL resume)
{
    Obj *o = (Obj *)h;
    (void)fn; (void)arg; (void)resume;
    if (!o || period != 0 || due->QuadPart > 0) return FALSE;     /* nur einmalig, relativ */
    pthread_mutex_lock(&o->m);
    o->set = 0;
    o->due = now_ns() - due->QuadPart * 100;
    obj_wake(o);                        /* Wartende rechnen neu */
    pthread_mutex_unlock(&o->m);
    return TRUE;
}

/* Bereit? (o->m gehalten) Verbraucht ein automatisches Signal. */
static int obj_take(Obj *o)
{
    if (o->kind == K_TIMER && o->due && now_ns() >= o->due) {
        o->due = 0;
        o->set = 1;
    }
    if (!o->set) return 0;
    if (!o->manual) o->set = 0;
    return 1;
}

DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
    Obj *o = (Obj *)h;
    int64_t end = ms == INFINITE ? INT64_MAX : ms == 0 ? 0 : now_ns() + (int64_t)ms * 1000000;
    DWORD r = WAIT_OBJECT_0;
    if (!o) return WAIT_FAILED;
    pthread_mutex_lock(&o->m);
    while (!obj_take(o)) {
        int64_t t = end;
        if (ms == 0 || (end != INT64_MAX && now_ns() >= end)) { r = WAIT_TIMEOUT; break; }
        if (o->kind == K_TIMER && o->due && o->due < t) t = o->due;
        if (t == INT64_MAX) pthread_cond_wait(&o->c, &o->m);
        else cond_until(&o->c, &o->m, t);
    }
    pthread_mutex_unlock(&o->m);
    return r;
}

DWORD WaitForMultipleObjects(DWORD n, const HANDLE *h, BOOL all, DWORD ms)
{
    int64_t end = ms == INFINITE ? INT64_MAX : now_ns() + (int64_t)ms * 1000000;
    Waiter w;
    DWORD i, r = WAIT_FAILED;
    int k;
    if (all) {                          /* nur fuer bleibende Signale (Threadende) */
        for (i = 0; i < n; i++) {
            int64_t left = end == INT64_MAX ? 0 : end - now_ns();
            DWORD m = ms == INFINITE ? INFINITE : left <= 0 ? 0 : (DWORD)(left / 1000000 + 1);
            if (WaitForSingleObject(h[i], m) != WAIT_OBJECT_0) return WAIT_TIMEOUT;
        }
        return WAIT_OBJECT_0;
    }
    if (n == 1) return WaitForSingleObject(h[0], ms);
    pthread_mutex_init(&w.m, NULL);
    pthread_cond_init(&w.c, NULL);
    w.woken = 0;
    for (i = 0; i < n; i++) {
        Obj *o = (Obj *)h[i];
        pthread_mutex_lock(&o->m);
        for (k = 0; k < MAX_WAITERS && o->w[k]; k++) {}
        if (k < MAX_WAITERS) o->w[k] = &w;
        pthread_mutex_unlock(&o->m);
        if (k == MAX_WAITERS) { fprintf(stderr, "win32: zu viele Wartende\n"); abort(); }
    }
    for (;;) {
        int64_t t = end;
        for (i = 0; i < n; i++) {
            Obj *o = (Obj *)h[i];
            int ok;
            pthread_mutex_lock(&o->m);
            ok = obj_take(o);
            if (!ok && o->kind == K_TIMER && o->due && o->due < t) t = o->due;
            pthread_mutex_unlock(&o->m);
            if (ok) { r = WAIT_OBJECT_0 + i; goto out; }
        }
        if (end != INT64_MAX && now_ns() >= end) { r = WAIT_TIMEOUT; break; }
        pthread_mutex_lock(&w.m);
        while (!w.woken) {
            if (t == INT64_MAX) pthread_cond_wait(&w.c, &w.m);
            else if (!cond_until(&w.c, &w.m, t)) break;
        }
        w.woken = 0;
        pthread_mutex_unlock(&w.m);
    }
out:
    for (i = 0; i < n; i++) {
        Obj *o = (Obj *)h[i];
        pthread_mutex_lock(&o->m);
        for (k = 0; k < MAX_WAITERS; k++) if (o->w[k] == &w) o->w[k] = NULL;
        pthread_mutex_unlock(&o->m);
    }
    pthread_mutex_destroy(&w.m);
    pthread_cond_destroy(&w.c);
    return r;
}

/* ---- Threads ---- */
static pid_t own_tid(void)
{
#if defined(__APPLE__)
    uint64_t t = 0;
    pthread_threadid_np(NULL, &t);
    return (pid_t)t;
#else
    return (pid_t)syscall(SYS_gettid);
#endif
}

static __thread Obj *t_self;

static void thread_end(void)
{
    Obj *o = t_self;
    pthread_mutex_lock(&o->m);
    o->set = 1;
    obj_wake(o);
    pthread_mutex_unlock(&o->m);
    obj_drop(o);
}

void ExitThread(DWORD code)
{
    (void)code;
    if (t_self) thread_end();
    pthread_exit(NULL);
}

static void *thread_main(void *p)
{
    Obj *o = (Obj *)p;
    t_self = o;
    __atomic_store_n(&o->tid, own_tid(), __ATOMIC_RELEASE);
    o->fn(o->arg);
    thread_end();
    return NULL;
}

HANDLE CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID arg,
                    DWORD flags, LPDWORD id)
{
    Obj *o = obj_new(K_THREAD, 1);
    pthread_attr_t a;
    int e;
    (void)sa; (void)flags; (void)id;
    if (!o) return NULL;
    o->fn = fn;
    o->arg = arg;
    o->refs = 2;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    /* Gastcode ruft sich tief auf: mindestens so viel wie glibc sonst gibt */
    pthread_attr_setstacksize(&a, stack > (8u << 20) ? stack : 8u << 20);
    e = pthread_create(&o->thread, &a, thread_main, o);
    pthread_attr_destroy(&a);
    if (e) { free(o); return NULL; }
    return o;
}

HANDLE GetCurrentThread(void) { return (HANDLE)(intptr_t)-2; }
HANDLE GetCurrentProcess(void) { return (HANDLE)(intptr_t)-3; }
DWORD GetCurrentThreadId(void) { return (DWORD)own_tid(); }
DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }

BOOL SetThreadPriority(HANDLE t, int prio)
{
#if defined(__linux__)
    /* Nachrangig darf jeder; hoeher braucht Rechte und wird dann ignoriert. */
    pid_t tid = t == GetCurrentThread() ? own_tid() : 0;
    int i;
    if (!tid)
        for (i = 0; i < 100 && !(tid = __atomic_load_n(&((Obj *)t)->tid, __ATOMIC_ACQUIRE)); i++) Sleep(1);
    return tid && setpriority(PRIO_PROCESS, (id_t)tid, prio < 0 ? 5 : prio > 0 ? -5 : 0) == 0;
#elif defined(__APPLE__)
    struct sched_param sp = { 0 };
    int pol = SCHED_OTHER;
    pthread_t th = t == GetCurrentThread() ? pthread_self() : ((Obj *)t)->thread;
    if (pthread_getschedparam(th, &pol, &sp) != 0) return FALSE;
    sp.sched_priority = prio < 0 ? 20 : prio > 0 ? 45 : 31;     /* 31 = Vorgabe von macOS */
    return pthread_setschedparam(th, pol, &sp) == 0;
#else
    (void)t; (void)prio;
    return FALSE;
#endif
}

BOOL QueryThreadCycleTime(HANDLE t, PULONG64 cycles)
{
    struct timespec s;
    if (t != GetCurrentThread() || clock_gettime(CLOCK_THREAD_CPUTIME_ID, &s) != 0) return FALSE;
    *cycles = (ULONG64)((int64_t)s.tv_sec * NS + s.tv_nsec);
    return TRUE;
}

void Sleep(DWORD ms)
{
    struct timespec t = ts_of((int64_t)ms * 1000000);
    if (ms == 0) { sched_yield(); return; }
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

/* ---- Zeit ---- */
BOOL QueryPerformanceCounter(LARGE_INTEGER *t) { t->QuadPart = now_ns(); return TRUE; }
BOOL QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = NS; return TRUE; }
ULONGLONG GetTickCount64(void) { return (ULONGLONG)(now_ns() / 1000000); }

void GetLocalTime(SYSTEMTIME *st)
{
    struct timespec t;
    struct tm m;
    clock_gettime(CLOCK_REALTIME, &t);
    localtime_r(&t.tv_sec, &m);
    st->wYear = (WORD)(m.tm_year + 1900);
    st->wMonth = (WORD)(m.tm_mon + 1);
    st->wDayOfWeek = (WORD)m.tm_wday;
    st->wDay = (WORD)m.tm_mday;
    st->wHour = (WORD)m.tm_hour;
    st->wMinute = (WORD)m.tm_min;
    st->wSecond = (WORD)m.tm_sec;
    st->wMilliseconds = (WORD)(t.tv_nsec / 1000000);
}

/* ---- Prozess und Module ---- */
#if defined(__APPLE__)
int _NSGetExecutablePath(char *buf, uint32_t *n);
#endif

DWORD GetModuleFileNameA(HMODULE m, LPSTR out, DWORD n)
{
    char buf[MAX_PATH * 4];
    ssize_t len;
    char *p;
    (void)m;
#if defined(__APPLE__)
    uint32_t cap = sizeof(buf);
    len = _NSGetExecutablePath(buf, &cap) == 0 ? (ssize_t)strlen(buf) : -1;
#else
    len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
#endif
    if (len <= 0 || (DWORD)len >= n) return 0;
    buf[len] = 0;
    for (p = buf; *p; p++) if (*p == '/') *p = '\\';
    memcpy(out, buf, (size_t)len + 1);
    return (DWORD)len;
}

DWORD GetModuleFileNameW(HMODULE m, LPWSTR out, DWORD n)
{
    char buf[MAX_PATH * 4];
    int k;
    if (!GetModuleFileNameA(m, buf, sizeof(buf))) return 0;
    k = MultiByteToWideChar(CP_UTF8, 0, buf, -1, out, (int)n);
    return k > 0 ? (DWORD)(k - 1) : 0;
}

HMODULE LoadLibraryA(LPCSTR name) { return dlopen(name, RTLD_NOW | RTLD_LOCAL); }
void *GetProcAddress(HMODULE m, LPCSTR name) { return dlsym(m, name); }
BOOL FreeLibrary(HMODULE m) { return dlclose(m) == 0; }

void GetSystemInfo(SYSTEM_INFO *si) { si->dwPageSize = (DWORD)sysconf(_SC_PAGESIZE); }

BOOLEAN SystemFunction036(PVOID buffer, ULONG size)
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd >= 0 ? read(fd, buffer, size) : -1;
    if (fd >= 0) close(fd);
    return n == (ssize_t)size;
}

WORD GetUserDefaultUILanguage(void)
{
    static const struct { const char *s; WORD id; } k[] = {
        { "de", LANG_GERMAN }, { "fr", LANG_FRENCH }, { "it", LANG_ITALIAN }, { "es", LANG_SPANISH }
    };
    static const char *const vars[] = { "LC_ALL", "LC_MESSAGES", "LANG" };
    const char *v = NULL;
    size_t i;
    for (i = 0; i < 3 && (!v || !*v); i++) v = getenv(vars[i]);
    for (i = 0; v && i < sizeof(k) / sizeof(k[0]); i++) if (strncmp(v, k[i].s, 2) == 0) return k[i].id;
    return LANG_ENGLISH;
}

/* Eine getrennte Verbindung soll ein Fehler sein, kein Programmende. */
__attribute__((constructor)) static void no_sigpipe(void) { signal(SIGPIPE, SIG_IGN); }

/* Benannter Mutex = Sperre auf einer Datei; faellt mit dem Prozess weg. */
HANDLE CreateMutexA(LPSECURITY_ATTRIBUTES sa, BOOL own, LPCSTR name)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    Obj *o = obj_new(K_LOCKFILE, 1);
    char path[MAX_PATH], *p;
    size_t base;
    (void)sa; (void)own;
    if (!o) return NULL;
    snprintf(path, sizeof(path), "%s/", dir && *dir ? dir : "/tmp");
    base = strlen(path);
    snprintf(path + base, sizeof(path) - base, "%s.lock", name);
    for (p = path + base; *p; p++) if (*p == '\\' || *p == '/' || *p == ' ') *p = '_';
    o->fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (o->fd < 0) { obj_drop(o); return NULL; }
    t_err = flock(o->fd, LOCK_EX | LOCK_NB) == 0 ? 0 : ERROR_ALREADY_EXISTS;
    return o;
}

/* ---- Speicher ---- */
typedef struct { uint8_t *base; size_t n; uint8_t *prot; } View;
static View g_view[4];
static size_t g_page_size;

HANDLE CreateFileMappingA(HANDLE f, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCSTR name)
{
    Obj *o = obj_new(K_SECTION, 1);
    off_t n = (off_t)(((uint64_t)hi << 32) | lo);
    (void)f; (void)sa; (void)prot; (void)name;
    if (!o) return NULL;
#if defined(__linux__)
    o->fd = memfd_create("gastspeicher", MFD_CLOEXEC);
#else
    {
        char nm[64];
        snprintf(nm, sizeof(nm), "/gast-%d-%llx", (int)getpid(), (unsigned long long)now_ns());
        o->fd = shm_open(nm, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (o->fd >= 0) shm_unlink(nm);
    }
#endif
    if (o->fd < 0 || ftruncate(o->fd, n) != 0) { obj_drop(o); return NULL; }
    snprintf(o->path, sizeof(o->path), "%llu", (unsigned long long)n);
    return o;
}

LPVOID MapViewOfFile(HANDLE sec, DWORD access, DWORD hi, DWORD lo, SIZE_T n)
{
    Obj *o = (Obj *)sec;
    void *p;
    int i;
    (void)access; (void)hi; (void)lo;
    if (!o) return NULL;
    p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, o->fd, 0);
    if (p == MAP_FAILED) return NULL;
    g_page_size = (size_t)sysconf(_SC_PAGESIZE);
    for (i = 0; i < 4 && g_view[i].base; i++) {}
    if (i < 4 && (g_view[i].prot = (uint8_t *)malloc(n / g_page_size + 1)) != NULL) {
        memset(g_view[i].prot, PAGE_READWRITE, n / g_page_size + 1);
        g_view[i].n = n;
        g_view[i].base = (uint8_t *)p;
    }
    return p;
}

BOOL UnmapViewOfFile(LPCVOID p)
{
    int i;
    for (i = 0; i < 4; i++)
        if (p && g_view[i].base == (const uint8_t *)p) {
            munmap(g_view[i].base, g_view[i].n);
            free(g_view[i].prot);
            memset(&g_view[i], 0, sizeof(g_view[i]));
            return TRUE;
        }
    return FALSE;
}

static uint8_t *view_prot(const void *a)
{
    int i;
    for (i = 0; i < 4; i++)
        if (g_view[i].base && (const uint8_t *)a >= g_view[i].base && (const uint8_t *)a < g_view[i].base + g_view[i].n)
            return g_view[i].prot + (size_t)((const uint8_t *)a - g_view[i].base) / g_page_size;
    return NULL;
}

BOOL VirtualProtect(LPVOID p, SIZE_T n, DWORD prot, PDWORD old)
{
    uintptr_t lo = (uintptr_t)p, hi = lo + n, pg = g_page_size ? g_page_size : (size_t)sysconf(_SC_PAGESIZE);
    int f = prot == PAGE_NOACCESS ? PROT_NONE : prot == PAGE_READONLY ? PROT_READ : PROT_READ | PROT_WRITE;
    uint8_t *v = view_prot(p);
    lo &= ~(pg - 1);
    hi = (hi + pg - 1) & ~(pg - 1);
    if (old) *old = v ? *v : PAGE_READWRITE;
    if (mprotect((void *)lo, hi - lo, f) != 0) return FALSE;
    if (v) memset(v, (int)prot, (hi - lo) / pg);
    return TRUE;
}

SIZE_T VirtualQuery(LPCVOID p, MEMORY_BASIC_INFORMATION *out, SIZE_T n)
{
    uint8_t *v = view_prot(p);
    if (!v) return 0;
    memset(out, 0, n);
    out->BaseAddress = (PVOID)((uintptr_t)p & ~(g_page_size - 1));
    out->Protect = *v;
    return n;
}

/* Stand des Threads aus dem Signal: Befehl, Stapel, Schreibzugriff? */
#if defined(__aarch64__)
#define ESR_WNR(e) ((ULONG_PTR)((e) >> 6) & 1u)     /* Datenzugriff: "Write not Read" */
#endif
static void fault_info(const void *uc, CONTEXT *c, ULONG_PTR *wr)
{
#if defined(__linux__) && defined(__x86_64__)
    const ucontext_t *u = (const ucontext_t *)uc;
    *wr = (ULONG_PTR)(u->uc_mcontext.gregs[REG_ERR] >> 1) & 1u;
    c->Rip = (DWORD64)u->uc_mcontext.gregs[REG_RIP];
    c->Rsp = (DWORD64)u->uc_mcontext.gregs[REG_RSP];
#elif defined(__linux__) && defined(__aarch64__)
    /* Liste von Saetzen { Kennung, Laenge, Inhalt }, einer davon mit ESR */
    const ucontext_t *u = (const ucontext_t *)uc;
    const uint8_t *p = (const uint8_t *)u->uc_mcontext.__reserved, *end = p + sizeof(u->uc_mcontext.__reserved);
    c->Rip = u->uc_mcontext.pc;
    c->Rsp = u->uc_mcontext.sp;
    while (p + 16 <= end) {
        uint32_t h[2];
        uint64_t esr;
        memcpy(h, p, sizeof(h));
        if (h[0] == 0u || h[1] < 16u) break;
        if (h[0] == 0x45535201u) { memcpy(&esr, p + 8, sizeof(esr)); *wr = ESR_WNR(esr); break; }
        p += h[1];
    }
#elif defined(__APPLE__) && defined(__aarch64__)
    const ucontext_t *u = (const ucontext_t *)uc;
    *wr = ESR_WNR(u->uc_mcontext->__es.__esr);
    c->Rip = (DWORD64)__darwin_arm_thread_state64_get_pc(u->uc_mcontext->__ss);
    c->Rsp = (DWORD64)__darwin_arm_thread_state64_get_sp(u->uc_mcontext->__ss);
#else
    (void)uc; (void)c; (void)wr;
#endif
}

/* ---- Zugriffsfehler: der Handler laeuft im betroffenen Thread, wie unter
 * Windows. Der Fehler entsteht im Gastspeicher, nie mitten in libc. ---- */
static PVECTORED_EXCEPTION_HANDLER g_veh;
static LPTOP_LEVEL_EXCEPTION_FILTER g_top;
static int g_sig_on;

static void on_signal(int sig, siginfo_t *si, void *uc)
{
    EXCEPTION_RECORD r;
    CONTEXT c;
    EXCEPTION_POINTERS ep = { &r, &c };
    int saved = errno;
    memset(&r, 0, sizeof(r));
    memset(&c, 0, sizeof(c));
    r.ExceptionCode = sig == SIGSEGV || sig == SIGBUS ? EXCEPTION_ACCESS_VIOLATION : 0xC0000000u | (DWORD)sig;
    r.NumberParameters = 2;
    r.ExceptionInformation[1] = (ULONG_PTR)si->si_addr;
    fault_info(uc, &c, &r.ExceptionInformation[0]);
    r.ExceptionAddress = (PVOID)(uintptr_t)c.Rip;
    if ((sig == SIGSEGV || sig == SIGBUS) && g_veh && g_veh(&ep) == EXCEPTION_CONTINUE_EXECUTION) {
        errno = saved;
        return;
    }
    if (g_top) {
        LPTOP_LEVEL_EXCEPTION_FILTER f = g_top;
        g_top = NULL;
        f(&ep);
    }
    signal(sig, SIG_DFL);               /* Befehl laeuft noch einmal: normales Ende mit Kernabbild */
    if (sig == SIGABRT) raise(sig);
}

static void signals_on(void)
{
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    struct sigaction a;
    size_t i;
    if (g_sig_on) return;
    g_sig_on = 1;
    memset(&a, 0, sizeof(a));
    a.sa_sigaction = on_signal;
    a.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESTART;
    sigemptyset(&a.sa_mask);
    for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) sigaction(sigs[i], &a, NULL);
}

PVOID AddVectoredExceptionHandler(ULONG first, PVECTORED_EXCEPTION_HANDLER fn)
{
    (void)first;
    g_veh = fn;
    signals_on();
    return (PVOID)(uintptr_t)fn;
}

ULONG RemoveVectoredExceptionHandler(PVOID h) { (void)h; g_veh = NULL; return 1; }

LPTOP_LEVEL_EXCEPTION_FILTER SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER fn)
{
    LPTOP_LEVEL_EXCEPTION_FILTER old = g_top;
    g_top = fn;
    signals_on();
    return old;
}

/* ---- Dateien ---- */
static const char *px_path(const char *in, char *out)
{
    size_t i;
    for (i = 0; in[i] && i < MAX_PATH * 4 - 1; i++) out[i] = in[i] == '\\' ? '/' : in[i];
    out[i] = 0;
    return out;
}

static int px_wide(const wchar_t *in, char *out)
{
    char t[MAX_PATH * 4];
    if (WideCharToMultiByte(CP_UTF8, 0, in, -1, t, sizeof(t), NULL, NULL) <= 0) { out[0] = 0; return 0; }
    px_path(t, out);
    return 1;
}

FILE *px_fopen(const char *path, const char *mode)
{
    char b[MAX_PATH * 4];
    return fopen(px_path(path, b), mode);
}

FILE *_wfopen(const wchar_t *path, const wchar_t *mode)
{
    char b[MAX_PATH * 4], m[8];
    int i;
    for (i = 0; i < 7 && mode[i]; i++) m[i] = (char)mode[i];
    m[i] = 0;
    return px_wide(path, b) ? fopen(b, m) : NULL;
}

int px_truncate(int fd, int64_t n) { return ftruncate(fd, (off_t)n); }

int px_mkdir(const char *path)
{
    char b[MAX_PATH * 4];
    return mkdir(px_path(path, b), 0777);
}

BOOL SetCurrentDirectoryW(LPCWSTR p)
{
    char b[MAX_PATH * 4];
    return px_wide(p, b) && chdir(b) == 0;
}

BOOL CreateDirectoryA(LPCSTR p, LPSECURITY_ATTRIBUTES sa) { (void)sa; return px_mkdir(p) == 0; }

BOOL DeleteFileA(LPCSTR p)
{
    char b[MAX_PATH * 4];
    return unlink(px_path(p, b)) == 0;
}

BOOL MoveFileExA(LPCSTR a, LPCSTR b, DWORD flags)
{
    char x[MAX_PATH * 4], y[MAX_PATH * 4];
    px_path(a, x);
    px_path(b, y);
    if (!(flags & MOVEFILE_REPLACE_EXISTING) && access(y, F_OK) == 0) return FALSE;
    return rename(x, y) == 0;
}

BOOL CopyFileA(LPCSTR a, LPCSTR b, BOOL fail_if_exists)
{
    char x[MAX_PATH * 4], y[MAX_PATH * 4], buf[65536];
    int in = open(px_path(a, x), O_RDONLY | O_CLOEXEC), out, ok = 1;
    ssize_t n;
    if (in < 0) return FALSE;
    out = open(px_path(b, y), O_WRONLY | O_CREAT | O_CLOEXEC | (fail_if_exists ? O_EXCL : O_TRUNC), 0666);
    if (out < 0) { close(in); return FALSE; }
    while ((n = read(in, buf, sizeof(buf))) > 0) if (write(out, buf, (size_t)n) != n) { ok = 0; break; }
    if (n < 0) ok = 0;
    close(in);
    if (close(out) != 0) ok = 0;
    return ok;
}

static int stat_attr(const char *p, WIN32_FILE_ATTRIBUTE_DATA *d)
{
    struct stat st;
    uint64_t t;
    memset(d, 0, sizeof(*d));
    if (stat(p, &st) != 0) return 0;
    d->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
#if defined(__APPLE__)
    t = (uint64_t)st.st_mtimespec.tv_sec * 10000000u + (uint64_t)st.st_mtimespec.tv_nsec / 100u;
#else
    t = (uint64_t)st.st_mtim.tv_sec * 10000000u + (uint64_t)st.st_mtim.tv_nsec / 100u;
#endif
    t += 116444736000000000ull;         /* 1601 bis 1970 */
    d->ftLastWriteTime.dwLowDateTime = (DWORD)t;
    d->ftLastWriteTime.dwHighDateTime = (DWORD)(t >> 32);
    d->nFileSizeLow = (DWORD)st.st_size;
    d->nFileSizeHigh = (DWORD)((uint64_t)st.st_size >> 32);
    return 1;
}

DWORD GetFileAttributesW(LPCWSTR p)
{
    char b[MAX_PATH * 4];
    WIN32_FILE_ATTRIBUTE_DATA d;
    return px_wide(p, b) && stat_attr(b, &d) ? d.dwFileAttributes : INVALID_FILE_ATTRIBUTES;
}

BOOL GetFileAttributesExW(LPCWSTR p, int level, void *out)
{
    char b[MAX_PATH * 4];
    (void)level;
    return px_wide(p, b) && stat_attr(b, (WIN32_FILE_ATTRIBUTE_DATA *)out);
}

BOOL FindNextFileW(HANDLE h, WIN32_FIND_DATAW *fd)
{
    Obj *o = (Obj *)h;
    struct dirent *e;
    while ((e = readdir(o->dir)) != NULL) {
        char p[MAX_PATH * 4];
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (MultiByteToWideChar(CP_UTF8, 0, e->d_name, -1, fd->cFileName, 260) <= 0) continue;
        snprintf(p, sizeof(p), "%s/%s", o->path, e->d_name);
        if (!stat_attr(p, &d)) continue;
        fd->dwFileAttributes = d.dwFileAttributes;
        fd->nFileSizeHigh = d.nFileSizeHigh;
        fd->nFileSizeLow = d.nFileSizeLow;
        return TRUE;
    }
    return FALSE;
}

HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW *fd)
{
    char b[MAX_PATH * 4];
    size_t n;
    Obj *o;
    if (!px_wide(pattern, b) || (n = strlen(b)) < 2 || strcmp(b + n - 2, "/*") != 0) return INVALID_HANDLE_VALUE;
    b[n - 2] = 0;
    if ((o = obj_new(K_FIND, 1)) == NULL) return INVALID_HANDLE_VALUE;
    snprintf(o->path, sizeof(o->path), "%s", b);
    o->dir = opendir(b);
    if (!o->dir || !FindNextFileW(o, fd)) { obj_drop(o); return INVALID_HANDLE_VALUE; }
    return o;
}

BOOL FindClose(HANDLE h) { return CloseHandle(h); }

/* ---- Zeichen ---- */
int MultiByteToWideChar(UINT cp, DWORD flags, LPCSTR s, int n, LPWSTR out, int cap)
{
    const uint8_t *p = (const uint8_t *)s, *end = p + (n < 0 ? strlen(s) + 1 : (size_t)n);
    int k = 0;
    (void)cp;
    while (p < end) {
        uint32_t c = *p++;
        int more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : -1;
        if (more > 0) c &= 0x3Fu >> more;
        while (more > 0 && p < end && (*p & 0xC0) == 0x80) { c = c << 6 | (*p++ & 0x3Fu); more--; }
        if (more != 0) {
            if (flags & MB_ERR_INVALID_CHARS) return 0;
            c = 0xFFFD;
        }
        if (cap > 0) {
            if (k >= cap) return 0;
            out[k] = (wchar_t)c;
        }
        k++;
    }
    return k;
}

int WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR s, int n, LPSTR out, int cap, LPCSTR def, BOOL *used)
{
    size_t i, len = n < 0 ? wcslen(s) + 1 : (size_t)n;
    int k = 0;
    (void)cp; (void)flags; (void)def; (void)used;
    for (i = 0; i < len; i++) {
        uint32_t c = (uint32_t)s[i];
        char b[4];
        int m = 0;
        if (c < 0x80) b[m++] = (char)c;
        else if (c < 0x800) { b[m++] = (char)(0xC0 | c >> 6); b[m++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) {
            b[m++] = (char)(0xE0 | c >> 12); b[m++] = (char)(0x80 | (c >> 6 & 63)); b[m++] = (char)(0x80 | (c & 63));
        } else {
            b[m++] = (char)(0xF0 | c >> 18); b[m++] = (char)(0x80 | (c >> 12 & 63));
            b[m++] = (char)(0x80 | (c >> 6 & 63)); b[m++] = (char)(0x80 | (c & 63));
        }
        if (cap > 0) {
            if (k + m > cap) return 0;
            memcpy(out + k, b, (size_t)m);
        }
        k += m;
    }
    return k;
}
