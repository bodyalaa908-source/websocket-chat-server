/*
 * main.c - program entry point: options, logger, Winsock, Ctrl+C, console.
 *
 * Usage: wschat_server [-p port] [-b bind_ip] [-l logfile] [-v]
 *   -p  TCP port (default 9001)
 *   -b  bind address (default: all interfaces; use 127.0.0.1 for local only)
 *   -l  also write the log to this file
 *   -v  verbose (debug) logging, includes chat text
 * Console commands while running: quit | clients | rooms
 */
#include "config.h"
#include "logger.h"
#include "platform.h"
#include "room.h"
#include "client.h"
#include "server.h"
#include "socket.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Runs in a new thread created by Windows when Ctrl+C / Ctrl+Break /
 * closing the console window happens. */
static BOOL WINAPI on_console_event(DWORD type)
{
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
        LOG_I("console event %lu received: stopping", (unsigned long)type);
        server_request_stop();
        return TRUE;                 /* handled: do not kill the process */
    default:
        return FALSE;
    }
}

/* Reads admin commands from stdin. Ends silently on EOF. */
static DWORD WINAPI console_thread(LPVOID unused)
{
    char line[64];
    (void)unused;

    while (fgets(line, sizeof line, stdin) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0 || strcmp(line, "stop") == 0) {
            server_request_stop();
            break;
        } else if (strcmp(line, "clients") == 0) {
            LOG_I("connected clients: %d", client_count());
        } else if (strcmp(line, "rooms") == 0) {
            char list[MAX_ROOMS * (ROOM_MAX + 8) + 1];
            room_list(list, sizeof list);
            LOG_I("rooms (%d): %s", room_count(), list);
        } else if (line[0] != '\0') {
            LOG_I("unknown command '%s' (try: quit, clients, rooms)", line);
        }
    }
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s [-p port] [-b bind_ip] [-l logfile] [-v]\n", prog);
}

int main(int argc, char **argv)
{
    server_config_t cfg;
    const char *log_file = NULL;
    log_level_t level = LOG_INFO;
    HANDLE h;
    int i, rc;

    cfg.port = DEFAULT_PORT;
    cfg.bind_ip = NULL;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            cfg.port = atoi(argv[++i]);
            if (cfg.port < 1 || cfg.port > 65535) {
                fprintf(stderr, "invalid port\n");
                return 2;
            }
        } else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
            cfg.bind_ip = argv[++i];
        } else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
            log_file = argv[++i];
        } else if (strcmp(argv[i], "-v") == 0) {
            level = LOG_DEBUG;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (logger_init(log_file, level) != 0)
        return 1;
    if (net_init() != 0) {
        logger_close();
        return 1;
    }

    SetConsoleCtrlHandler(on_console_event, TRUE);
    h = CreateThread(NULL, 0, console_thread, NULL, 0, NULL);
    if (h != NULL)
        CloseHandle(h);

    rc = server_run(&cfg);

    net_cleanup();
    logger_close();
    return rc;
}
