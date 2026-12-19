/*
 * platform.h - the one place where Windows headers are included.
 *
 * Why a header just for this?
 *   - winsock2.h MUST be included before windows.h, otherwise the old
 *     winsock.h gets pulled in and you get hundreds of redefinition errors.
 *   - WIN32_LEAN_AND_MEAN stops windows.h from including winsock.h itself.
 *   - _WIN32_WINNT 0x0601 = "Windows 7 or newer"; it enables inet_pton etc.
 */
#ifndef PLATFORM_H
#define PLATFORM_H

#ifndef _WIN32
#error "This project targets Windows (Winsock2). Build it on Windows 10/11."
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#endif /* PLATFORM_H */
