/*
 * OPTIONAL DEVELOPER AID - not used when building on Windows.
 *
 * A tiny stand-in for <windows.h>/<winsock2.h> that maps the ~30 Win32 and
 * Winsock calls this project uses onto POSIX. It lets the UNMODIFIED server
 * sources be compiled on Linux/WSL so the tests can also run under
 * AddressSanitizer and ThreadSanitizer. See tests/linux_shim/Makefile.
 */
#ifndef SHIM_WINDOWS_H
#define SHIM_WINDOWS_H

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef int            SOCKET;
typedef int            LONG;
typedef unsigned int   DWORD;
typedef unsigned short WORD;
typedef unsigned long long ULONGLONG;
typedef int            BOOL;
typedef void          *HANDLE;
typedef void          *LPVOID;
typedef const void    *LPCVOID;
typedef char          *LPSTR;
typedef const char    *LPCSTR;
typedef pthread_mutex_t CRITICAL_SECTION;
typedef int            WSADATA;
typedef struct { int64_t QuadPart; } LARGE_INTEGER;
typedef struct { WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME;

#define WINAPI
#define TRUE 1
#define FALSE 0
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR   (-1)
#define MAKEWORD(a, b) ((WORD)(((a) & 0xff) | (((b) & 0xff) << 8)))
#define SD_RECV 0
#define SD_SEND 1
#define SD_BOTH 2
#define WSAETIMEDOUT   10060
#define WSAEWOULDBLOCK 10035
#define SO_EXCLUSIVEADDRUSE 0x7FFFFFFC
#define FORMAT_MESSAGE_FROM_SYSTEM    0x1000
#define FORMAT_MESSAGE_IGNORE_INSERTS 0x0200
#define CTRL_C_EVENT 0
#define CTRL_BREAK_EVENT 1
#define CTRL_CLOSE_EVENT 2

typedef DWORD (*LPTHREAD_START_ROUTINE)(LPVOID);
typedef BOOL  (*PHANDLER_ROUTINE)(DWORD);

/* ---- implemented in shim.c ---- */
void  InitializeCriticalSection(CRITICAL_SECTION *cs);
HANDLE CreateThread(void *attr, size_t stack, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD flags, DWORD *id);
BOOL  SetConsoleCtrlHandler(PHANDLER_ROUTINE h, BOOL add);
int   WSAGetLastError(void);
int   WSAStartup(WORD v, WSADATA *d);
int   setsockopt_shim(int s, int level, int name, const void *val, int len);
SOCKET accept_shim(SOCKET s, struct sockaddr *a, int *len);
int   getpeername_shim(SOCKET s, struct sockaddr *a, int *len);
int   getsockname_shim(SOCKET s, struct sockaddr *a, int *len);
DWORD FormatMessageA(DWORD flags, LPCVOID src, DWORD id, DWORD lang, LPSTR buf, DWORD size, void *args);
void  GetLocalTime(SYSTEMTIME *t);
DWORD GetCurrentThreadId(void);
ULONGLONG GetTickCount64(void);
BOOL  QueryPerformanceFrequency(LARGE_INTEGER *f);
BOOL  QueryPerformanceCounter(LARGE_INTEGER *c);

/* ---- trivial ones, inline ---- */
static inline void DeleteCriticalSection(CRITICAL_SECTION *cs) { pthread_mutex_destroy(cs); }
static inline void EnterCriticalSection(CRITICAL_SECTION *cs)  { pthread_mutex_lock(cs); }
static inline void LeaveCriticalSection(CRITICAL_SECTION *cs)  { pthread_mutex_unlock(cs); }
static inline LONG InterlockedIncrement(volatile LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedDecrement(volatile LONG *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG xchg, LONG cmp) { __atomic_compare_exchange_n(p, &cmp, xchg, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return cmp; }
static inline BOOL CloseHandle(HANDLE h) { (void)h; return TRUE; }
static inline void Sleep(DWORD ms) { usleep(ms * 1000u); }
static inline DWORD GetLastError(void) { return (DWORD)errno; }
static inline int  WSACleanup(void) { return 0; }
static inline int  closesocket(SOCKET s) { return close(s); }

/* Winsock calls whose Linux signature differs: redirect to the shim. */
#define setsockopt   setsockopt_shim
#define accept       accept_shim
#define getpeername  getpeername_shim
#define getsockname  getsockname_shim
#define select(n, r, w, e, t) select(FD_SETSIZE, (r), (w), (e), (t))

#endif
