/*
 * logger.h - thread-safe, timestamped logging to console and (optionally) file.
 */
#ifndef LOGGER_H
#define LOGGER_H

typedef enum { LOG_DEBUG = 0, LOG_INFO, LOG_WARN, LOG_ERROR } log_level_t;

/* file_path may be NULL (console only). Returns 0 on success, -1 on error. */
int  logger_init(const char *file_path, log_level_t min_level);
void logger_close(void);

/* printf-style logging. Safe to call from any thread. */
void log_msg(log_level_t level, const char *fmt, ...);

/* Short names so call sites stay readable: LOG_I("started on port %d", p) */
#define LOG_D(...) log_msg(LOG_DEBUG, __VA_ARGS__)
#define LOG_I(...) log_msg(LOG_INFO,  __VA_ARGS__)
#define LOG_W(...) log_msg(LOG_WARN,  __VA_ARGS__)
#define LOG_E(...) log_msg(LOG_ERROR, __VA_ARGS__)

#endif /* LOGGER_H */
