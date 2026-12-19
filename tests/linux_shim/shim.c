#include "windows.h"
#undef setsockopt
#undef accept
#undef getpeername
#undef getsockname
#include <limits.h>
#include <signal.h>
#include <sys/syscall.h>

void InitializeCriticalSection(CRITICAL_SECTION *cs)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);   /* Windows CS are recursive */
    pthread_mutex_init(cs, &a);
    pthread_mutexattr_destroy(&a);
}

typedef struct { LPTHREAD_START_ROUTINE fn; LPVOID arg; } tramp_t;
static void *tramp(void *p) { tramp_t t = *(tramp_t *)p; free(p); t.fn(t.arg); return NULL; }

HANDLE CreateThread(void *attr, size_t stack, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD flags, DWORD *id)
{
    pthread_t th; pthread_attr_t pa; tramp_t *t = malloc(sizeof *t);
    (void)attr; (void)flags; (void)id;
    if (!t) return NULL;
    t->fn = fn; t->arg = arg;
    pthread_attr_init(&pa);
    if (stack >= (size_t)PTHREAD_STACK_MIN) pthread_attr_setstacksize(&pa, stack);
    pthread_attr_setdetachstate(&pa, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &pa, tramp, t) != 0) { free(t); pthread_attr_destroy(&pa); return NULL; }
    pthread_attr_destroy(&pa);
    return (HANDLE)1;
}

/* Ctrl+C emulation: SIGINT/SIGTERM are blocked everywhere and collected by one thread. */
static PHANDLER_ROUTINE g_handler;
static void *sig_thread(void *unused)
{
    sigset_t set; int sig;
    (void)unused;
    sigemptyset(&set); sigaddset(&set, SIGINT); sigaddset(&set, SIGTERM);
    for (;;) {
        if (sigwait(&set, &sig) != 0) continue;
        if (g_handler) g_handler(CTRL_C_EVENT);
    }
    return NULL;
}
__attribute__((constructor)) static void shim_init(void)
{
    sigset_t set; pthread_t t;
    signal(SIGPIPE, SIG_IGN);
    sigemptyset(&set); sigaddset(&set, SIGINT); sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    pthread_create(&t, NULL, sig_thread, NULL);
    pthread_detach(t);
}
BOOL SetConsoleCtrlHandler(PHANDLER_ROUTINE h, BOOL add) { g_handler = add ? h : NULL; return TRUE; }

int WSAGetLastError(void)
{
    if (errno == EAGAIN || errno == EWOULDBLOCK) return WSAETIMEDOUT;   /* SO_RCVTIMEO expiry */
    if (errno == ECONNRESET) return 10054;
    return errno;
}
int WSAStartup(WORD v, WSADATA *d) { (void)v; (void)d; return 0; }

int setsockopt_shim(int s, int level, int name, const void *val, int len)
{
    if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
        DWORD ms = *(const DWORD *)val;                       /* Windows: DWORD milliseconds */
        struct timeval tv; tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
        return setsockopt(s, level, name, &tv, sizeof tv);
    }
    if (level == SOL_SOCKET && name == SO_EXCLUSIVEADDRUSE) {  /* closest POSIX equivalent */
        int on = 1; return setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    }
    return setsockopt(s, level, name, val, (socklen_t)len);
}
SOCKET accept_shim(SOCKET s, struct sockaddr *a, int *len)
{ socklen_t l = len ? (socklen_t)*len : 0; int r = accept(s, a, len ? &l : NULL); if (len) *len = (int)l; return r; }
int getpeername_shim(SOCKET s, struct sockaddr *a, int *len)
{ socklen_t l = (socklen_t)*len; int r = getpeername(s, a, &l); *len = (int)l; return r; }
int getsockname_shim(SOCKET s, struct sockaddr *a, int *len)
{ socklen_t l = (socklen_t)*len; int r = getsockname(s, a, &l); *len = (int)l; return r; }

DWORD FormatMessageA(DWORD f, LPCVOID src, DWORD id, DWORD lang, LPSTR buf, DWORD size, void *args)
{ (void)f; (void)src; (void)lang; (void)args; return (DWORD)snprintf(buf, size, "%s", strerror((int)id)); }
void GetLocalTime(SYSTEMTIME *t)
{
    struct timespec ts; struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts); localtime_r(&ts.tv_sec, &tm);
    t->wYear = tm.tm_year + 1900; t->wMonth = tm.tm_mon + 1; t->wDay = tm.tm_mday;
    t->wHour = tm.tm_hour; t->wMinute = tm.tm_min; t->wSecond = tm.tm_sec; t->wMilliseconds = ts.tv_nsec / 1000000;
}
DWORD GetCurrentThreadId(void) { return (DWORD)syscall(SYS_gettid); }
ULONGLONG GetTickCount64(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (ULONGLONG)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
BOOL QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = 1000000000LL; return TRUE; }
BOOL QueryPerformanceCounter(LARGE_INTEGER *c) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); c->QuadPart = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec; return TRUE; }
