/* Der Teil der Win32-Schnittstelle, den die Runtime benutzt, fuer Linux (und
 * spaeter macOS). Nur im Suchpfad, wenn nicht fuer Windows gebaut wird
 * (tools/build.py --target); Umsetzung in ../win32.c, siehe docs/LINUX.md.
 *
 * Pfade: die Runtime schreibt sie mit '\\'. Alle Dateifunktionen hier und die
 * unten ersetzten von libc nehmen beides und reichen '/' weiter. */
#ifndef POSIX_WINDOWS_H
#define POSIX_WINDOWS_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <wchar.h>

typedef int32_t LONG, INT, BOOL, WINBOOL, HRESULT, *PLONG, *LPLONG;
typedef uint32_t DWORD, ULONG, UINT, UINT32, *PDWORD, *LPDWORD, *PULONG;
typedef int64_t LONGLONG, INT64, LONG64, __int64;
typedef uint64_t ULONGLONG, DWORD64, UINT64, ULONG64, *PDWORD64, *PULONG64;
typedef int16_t SHORT;
typedef uint16_t WORD, USHORT, UINT16;
typedef uint8_t BYTE, UINT8, UCHAR, BOOLEAN;
typedef int8_t INT8;
typedef int16_t INT16;
typedef int32_t INT32;
typedef char CHAR, *LPSTR, *PSTR;
typedef const char *LPCSTR, *PCSTR;
typedef wchar_t WCHAR, *LPWSTR, *PWSTR;
typedef const wchar_t *LPCWSTR, *PCWSTR;
typedef float FLOAT;
typedef double DOUBLE;
typedef void *PVOID, *LPVOID, *HANDLE, *HMODULE, *HINSTANCE, *HWND, *HDC, *HMONITOR, *HFONT, *HBITMAP, *HGDIOBJ;
typedef const void *LPCVOID;
typedef size_t SIZE_T;
typedef intptr_t LONG_PTR, INT_PTR, LRESULT, LPARAM;
typedef uintptr_t ULONG_PTR, UINT_PTR, DWORD_PTR, WPARAM;
typedef ULONG_PTR *PULONG_PTR;
#define VOID void
#define CONST const
#define TRUE 1
#define FALSE 0
#define WINAPI
#define CALLBACK
#define NTAPI
#define STDMETHODCALLTYPE
#define STDAPICALLTYPE
#define __stdcall
#define __cdecl
#define DECLSPEC_NOVTABLE
#define FORCEINLINE static inline __attribute__((always_inline))
#define __MSABI_LONG(x) x
#define __C89_NAMELESS __extension__
#define __C89_NAMELESSUNIONNAME
#define __C89_NAMELESSUNIONNAME1
#define __C89_NAMELESSUNIONNAME2
#define __C89_NAMELESSSTRUCTNAME
#define MAX_PATH 1024
#define INFINITE 0xFFFFFFFFu
#define LOWORD(v) ((WORD)((uintptr_t)(v) & 0xFFFFu))
#define HIWORD(v) ((WORD)(((uintptr_t)(v) >> 16) & 0xFFFFu))
#define MAKELONG(a, b) ((LONG)(((WORD)(a)) | ((DWORD)((WORD)(b))) << 16))

typedef union { struct { DWORD LowPart; LONG HighPart; }; LONGLONG QuadPart; } LARGE_INTEGER;
typedef union { struct { DWORD LowPart; DWORD HighPart; }; ULONGLONG QuadPart; } ULARGE_INTEGER;
typedef struct { DWORD LowPart; LONG HighPart; } LUID;
typedef struct { LONG left, top, right, bottom; } RECT, D3D_RECT_;
typedef struct { LONG x, y; } POINT;
typedef struct { LONG cx, cy; } SIZE;
typedef struct { DWORD dwLowDateTime, dwHighDateTime; } FILETIME;
typedef struct { WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME;
typedef struct { DWORD nLength; LPVOID lpSecurityDescriptor; BOOL bInheritHandle; } SECURITY_ATTRIBUTES,
    *LPSECURITY_ATTRIBUTES;

/* ---- COM-Grundlagen fuer d3d11.h ---- */
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID, IID, CLSID;
#define GUID_DEFINED
#define REFIID const IID *const
#define REFGUID const GUID *const
#define REFCLSID const IID *const
#ifdef INITGUID
#define DEFINE_GUID(n, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
    extern const GUID n; \
    const GUID n __attribute__((weak)) = { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }
#else
#define DEFINE_GUID(n, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) extern const GUID n
#endif
static inline int IsEqualGUID_(const GUID *a, const GUID *b) { return memcmp(a, b, sizeof(*a)) == 0; }
#define IsEqualGUID(a, b) IsEqualGUID_(a, b)
#define IsEqualIID(a, b) IsEqualGUID_(a, b)
#define interface struct
#define EXTERN_C extern
#define BEGIN_INTERFACE
#define END_INTERFACE
#define MIDL_INTERFACE(x) struct
#define CONST_VTBL const
typedef struct IUnknown IUnknown;
typedef struct IUnknownVtbl {
    HRESULT (*QueryInterface)(IUnknown *, REFIID, void **);
    ULONG (*AddRef)(IUnknown *);
    ULONG (*Release)(IUnknown *);
} IUnknownVtbl;
struct IUnknown { const IUnknownVtbl *lpVtbl; };
#define IUnknown_QueryInterface(p, i, o) (p)->lpVtbl->QueryInterface(p, i, o)
#define IUnknown_AddRef(p) (p)->lpVtbl->AddRef(p)
#define IUnknown_Release(p) (p)->lpVtbl->Release(p)
#define S_OK ((HRESULT)0)
#define S_FALSE ((HRESULT)1)
#define E_FAIL ((HRESULT)0x80004005)
#define E_NOTIMPL ((HRESULT)0x80004001)
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define _HRESULT_TYPEDEF_(x) ((HRESULT)x)
#define DXGI_ERROR_WAS_STILL_DRAWING ((HRESULT)0x887A000A)
#define DXGI_ERROR_DEVICE_REMOVED ((HRESULT)0x887A0005)
#define DXGI_ERROR_DEVICE_RESET ((HRESULT)0x887A0007)
#define SUCCEEDED(h) ((HRESULT)(h) >= 0)
#define FAILED(h) ((HRESULT)(h) < 0)

/* ---- Interlocked: wie unter Windows volle Sperre ---- */
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedDecrement(p) __atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedExchange(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedExchangeAdd(p, v) __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedOr(p, v) __atomic_fetch_or((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedAnd(p, v) __atomic_fetch_and((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedCompareExchange(p, v, c) __sync_val_compare_and_swap((p), (c), (v))
#define InterlockedIncrement64 InterlockedIncrement
#define InterlockedDecrement64 InterlockedDecrement
#define InterlockedExchange64 InterlockedExchange
#define InterlockedExchangeAdd64 InterlockedExchangeAdd
#define InterlockedOr64 InterlockedOr
#define InterlockedCompareExchange64 InterlockedCompareExchange
#define InterlockedExchangePointer(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedCompareExchangePointer(p, v, c) __sync_val_compare_and_swap((p), (c), (v))
#define MemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#if defined(__x86_64__)
#define YieldProcessor() __builtin_ia32_pause()
#else
#define YieldProcessor() __asm__ volatile("yield")
#endif

/* ---- Sperren. SRWLOCK ist hier ein Mutex: auch "Shared" ist exklusiv, die
 * Runtime haelt sie nur fuer kurze Kopien. ---- */
typedef pthread_mutex_t CRITICAL_SECTION, SRWLOCK;
typedef pthread_cond_t CONDITION_VARIABLE;
#define SRWLOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define CONDITION_VARIABLE_INIT PTHREAD_COND_INITIALIZER
void InitializeCriticalSection(CRITICAL_SECTION *cs);          /* rekursiv */
#define InitializeCriticalSectionAndSpinCount(c, n) InitializeCriticalSection(c)
#define DeleteCriticalSection(c) ((void)pthread_mutex_destroy(c))
#define EnterCriticalSection(c) ((void)pthread_mutex_lock(c))
#define LeaveCriticalSection(c) ((void)pthread_mutex_unlock(c))
#define TryEnterCriticalSection(c) (pthread_mutex_trylock(c) == 0)
#define InitializeSRWLock(l) ((void)pthread_mutex_init((l), NULL))
#define AcquireSRWLockExclusive(l) ((void)pthread_mutex_lock(l))
#define ReleaseSRWLockExclusive(l) ((void)pthread_mutex_unlock(l))
#define TryAcquireSRWLockExclusive(l) (pthread_mutex_trylock(l) == 0)
#define AcquireSRWLockShared AcquireSRWLockExclusive
#define ReleaseSRWLockShared ReleaseSRWLockExclusive
#define InitializeConditionVariable(c) ((void)pthread_cond_init((c), NULL))
#define WakeConditionVariable(c) ((void)pthread_cond_signal(c))
#define WakeAllConditionVariable(c) ((void)pthread_cond_broadcast(c))
BOOL SleepConditionVariableSRW(CONDITION_VARIABLE *c, SRWLOCK *l, DWORD ms, ULONG flags);
#define SleepConditionVariableCS(c, l, ms) SleepConditionVariableSRW((c), (l), (ms), 0)

/* ---- Threads, Ereignisse, Zeitgeber ---- */
typedef DWORD (*LPTHREAD_START_ROUTINE)(LPVOID);
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 258u
#define WAIT_FAILED 0xFFFFFFFFu
#define THREAD_PRIORITY_LOWEST (-2)
#define THREAD_PRIORITY_BELOW_NORMAL (-1)
#define THREAD_PRIORITY_NORMAL 0
#define THREAD_PRIORITY_ABOVE_NORMAL 1
#define THREAD_PRIORITY_HIGHEST 2
#define THREAD_PRIORITY_TIME_CRITICAL 15
#define TIMER_ALL_ACCESS 0
HANDLE CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID arg,
                    DWORD flags, LPDWORD id);
void ExitThread(DWORD code);
HANDLE GetCurrentThread(void);
DWORD GetCurrentThreadId(void);
BOOL SetThreadPriority(HANDLE t, int prio);
BOOL QueryThreadCycleTime(HANDLE t, PULONG64 cycles);          /* Nanosekunden CPU-Zeit */
HANDLE CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL set, LPCWSTR name);
#define CreateEventA(sa, m, s, n) CreateEventW(sa, m, s, NULL)
BOOL SetEvent(HANDLE h);
BOOL ResetEvent(HANDLE h);
HANDLE CreateWaitableTimerW(LPSECURITY_ATTRIBUTES sa, BOOL manual, LPCWSTR name);
#define CreateWaitableTimerExW(sa, name, flags, access) CreateWaitableTimerW(sa, FALSE, name)
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 2u
BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, void *fn, void *arg, BOOL resume);
DWORD WaitForSingleObject(HANDLE h, DWORD ms);
DWORD WaitForMultipleObjects(DWORD n, const HANDLE *h, BOOL all, DWORD ms);
BOOL CloseHandle(HANDLE h);
void Sleep(DWORD ms);
#define SwitchToThread() (sched_yield() == 0)
int sched_yield(void);

/* ---- Zeit ---- */
#define timeBeginPeriod(ms) ((void)0)
#define timeEndPeriod(ms) ((void)0)
BOOL QueryPerformanceCounter(LARGE_INTEGER *t);                /* Nanosekunden */
BOOL QueryPerformanceFrequency(LARGE_INTEGER *f);
ULONGLONG GetTickCount64(void);
void GetLocalTime(SYSTEMTIME *st);

/* ---- Prozess, Module, Fehler ---- */
#define ERROR_ALREADY_EXISTS 183u
DWORD GetLastError(void);
DWORD GetCurrentProcessId(void);
HANDLE GetCurrentProcess(void);
DWORD GetModuleFileNameA(HMODULE m, LPSTR out, DWORD n);       /* mit '\\' getrennt */
DWORD GetModuleFileNameW(HMODULE m, LPWSTR out, DWORD n);
#define GetModuleHandleA(n) ((HMODULE)NULL)
typedef struct { DWORD dwPageSize; } SYSTEM_INFO;
void GetSystemInfo(SYSTEM_INFO *si);
HMODULE LoadLibraryA(LPCSTR name);
void *GetProcAddress(HMODULE m, LPCSTR name);
BOOL FreeLibrary(HMODULE m);
BOOLEAN SystemFunction036(PVOID buffer, ULONG size);           /* Zufall */
/* Sprache der Umgebung (LANG), nur die des Spiels */
enum { LANG_ENGLISH = 9, LANG_GERMAN = 7, LANG_FRENCH = 12, LANG_ITALIAN = 16, LANG_SPANISH = 10 };
#define PRIMARYLANGID(l) ((l) & 0x3FF)
WORD GetUserDefaultUILanguage(void);
#define MB_OK 0u
#define MB_ICONERROR 0x10u
int MessageBoxA(HWND w, LPCSTR body, LPCSTR title, UINT flags);   /* window_sdl.c */
HANDLE CreateMutexA(LPSECURITY_ATTRIBUTES sa, BOOL own, LPCSTR name); /* nur ein Prozess je Name */

/* ---- Speicher und Zugriffsfehler ---- */
#define PAGE_NOACCESS 1u
#define PAGE_READONLY 2u
#define PAGE_READWRITE 4u
#define SEC_COMMIT 0x08000000u
#define FILE_MAP_ALL_ACCESS 0xF001Fu
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define EXCEPTION_ACCESS_VIOLATION 0xC0000005u
#define EXCEPTION_CONTINUE_SEARCH 0
#define EXCEPTION_CONTINUE_EXECUTION (-1)
typedef struct {
    DWORD ExceptionCode, NumberParameters;
    PVOID ExceptionAddress;
    ULONG_PTR ExceptionInformation[2];     /* 0 = lesen, 1 = schreiben; Adresse */
} EXCEPTION_RECORD;
typedef struct { DWORD64 Rip, Rsp; } CONTEXT;
typedef struct { EXCEPTION_RECORD *ExceptionRecord; CONTEXT *ContextRecord; } EXCEPTION_POINTERS;
typedef LONG (*PVECTORED_EXCEPTION_HANDLER)(EXCEPTION_POINTERS *);
typedef PVECTORED_EXCEPTION_HANDLER LPTOP_LEVEL_EXCEPTION_FILTER;
PVOID AddVectoredExceptionHandler(ULONG first, PVECTORED_EXCEPTION_HANDLER fn);   /* einer */
ULONG RemoveVectoredExceptionHandler(PVOID h);
LPTOP_LEVEL_EXCEPTION_FILTER SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER fn);
HANDLE CreateFileMappingA(HANDLE f, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCSTR name);
BOOL UnmapViewOfFile(LPCVOID p);
LPVOID MapViewOfFile(HANDLE sec, DWORD access, DWORD hi, DWORD lo, SIZE_T n);
#define PAGE_EXECUTE_READWRITE 0x40u
typedef struct { PVOID BaseAddress; DWORD Protect; } MEMORY_BASIC_INFORMATION;
SIZE_T VirtualQuery(LPCVOID p, MEMORY_BASIC_INFORMATION *out, SIZE_T n);   /* nur in Ansichten */
BOOL VirtualProtect(LPVOID p, SIZE_T n, DWORD prot, PDWORD old);

/* ---- Dateien ---- */
#define MOVEFILE_REPLACE_EXISTING 1u
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define GetFileExInfoStandard 0
typedef struct {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA;
typedef struct { DWORD dwFileAttributes, nFileSizeHigh, nFileSizeLow; WCHAR cFileName[260]; } WIN32_FIND_DATAW;
BOOL SetCurrentDirectoryW(LPCWSTR p);
BOOL CreateDirectoryA(LPCSTR p, LPSECURITY_ATTRIBUTES sa);
BOOL DeleteFileA(LPCSTR p);
BOOL MoveFileExA(LPCSTR a, LPCSTR b, DWORD flags);
BOOL CopyFileA(LPCSTR a, LPCSTR b, BOOL fail_if_exists);
DWORD GetFileAttributesW(LPCWSTR p);
BOOL GetFileAttributesExW(LPCWSTR p, int level, void *out);
HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW *fd);  /* nur <ordner>\* */
BOOL FindNextFileW(HANDLE h, WIN32_FIND_DATAW *fd);
BOOL FindClose(HANDLE h);

/* ---- Zeichen: jede Codepage gilt als UTF-8 ---- */
#define CP_ACP 0u
#define CP_UTF8 65001u
#define MB_ERR_INVALID_CHARS 8u
int MultiByteToWideChar(UINT cp, DWORD flags, LPCSTR s, int n, LPWSTR out, int cap);
int WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR s, int n, LPSTR out, int cap, LPCSTR def, BOOL *used);

/* ---- libc unter Microsoft-Namen, mit Pfaduebersetzung ---- */
FILE *px_fopen(const char *path, const char *mode);
FILE *_wfopen(const wchar_t *path, const wchar_t *mode);
int px_mkdir(const char *path);
#ifndef POSIX_NO_REMAP
#define fopen px_fopen
#endif
#define _mkdir(p) px_mkdir(p)
#define _fseeki64 fseeko
#define _ftelli64 ftello
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#define _strdup strdup
#define _wcsdup wcsdup
#define _fileno fileno
#define _snwprintf swprintf
#define _chsize_s(fd, n) ftruncate((fd), (n))
int ftruncate(int fd, long n);

/* ---- virtuelle Tastencodes (port.ini, Optionsmenue) ---- */
enum {
    VK_BACK = 0x08, VK_TAB = 0x09, VK_RETURN = 0x0D, VK_SHIFT = 0x10, VK_CONTROL, VK_MENU, VK_PAUSE,
    VK_CAPITAL, VK_ESCAPE = 0x1B, VK_SPACE = 0x20, VK_PRIOR, VK_NEXT, VK_END, VK_HOME, VK_LEFT, VK_UP,
    VK_RIGHT, VK_DOWN, VK_INSERT = 0x2D, VK_DELETE, VK_NUMPAD0 = 0x60, VK_MULTIPLY = 0x6A, VK_ADD,
    VK_SEPARATOR, VK_SUBTRACT, VK_DECIMAL, VK_DIVIDE, VK_F1 = 0x70, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6,
    VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12, VK_OEM_1 = 0xBA, VK_OEM_PLUS, VK_OEM_COMMA, VK_OEM_MINUS,
    VK_OEM_PERIOD, VK_OEM_2, VK_OEM_3, VK_OEM_4 = 0xDB, VK_OEM_5, VK_OEM_6, VK_OEM_7
};

#endif
