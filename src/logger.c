#include "logger.h"
#include "platform.h"

#include <stdarg.h>
#include <stdio.h>

static CRITICAL_SECTION g_lock;      /* serialises writes from all threads  */
static int              g_ready = 0; /* 1 after logger_init                 */
static FILE            *g_file = NULL;
static log_level_t      g_min = LOG_INFO;

static const char *level_name(log_level_t l)
{
    switch (l) {
    case LOG_DEBUG: return "DEBUG";
    case LOG_INFO:  return "INFO ";
    case LOG_WARN:  return "WARN ";
    default:        return "ERROR";
    }
}

int logger_init(const char *file_path, log_level_t min_level)
{
    InitializeCriticalSection(&g_lock);
    g_min = min_level;
    if (file_path != NULL) {
        g_file = fopen(file_path, "a");
        if (g_file == NULL) {
            fprintf(stderr, "cannot open log file '%s'\n", file_path);
            DeleteCriticalSection(&g_lock);
            return -1;
        }
    }
    g_ready = 1;
    return 0;
}

void logger_close(void)
{
    if (!g_ready)
        return;
    g_ready = 0;
    EnterCriticalSection(&g_lock);
    if (g_file != NULL) {
        fclose(g_file);
        g_file = NULL;
    }
    LeaveCriticalSection(&g_lock);
    DeleteCriticalSection(&g_lock);
}

/* Replace control characters so user text cannot forge extra log lines. */
static void sanitize(char *s)
{
    for (; *s; s++) {
        if ((unsigned char)*s < 0x20)
            *s = '?';
    }
}

void log_msg(log_level_t level, const char *fmt, ...)
{
    char body[1024];
    char line[1200];
    SYSTEMTIME t;
    va_list ap;

    if (!g_ready || level < g_min)
        return;

    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    sanitize(body);

    GetLocalTime(&t);
    snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d.%03d [%s] (t%lu) %s\n",
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
             t.wMilliseconds, level_name(level),
             (unsigned long)GetCurrentThreadId(), body);

    EnterCriticalSection(&g_lock);
    fputs(line, stdout);
    fflush(stdout);
    if (g_file != NULL) {
        fputs(line, g_file);
        fflush(g_file);
    }
    LeaveCriticalSection(&g_lock);
}
