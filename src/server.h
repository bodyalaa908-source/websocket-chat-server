/*
 * server.h - accept loop and graceful shutdown.
 */
#ifndef SERVER_H
#define SERVER_H

typedef struct {
    int         port;
    const char *bind_ip;     /* NULL = all interfaces */
} server_config_t;

/* Runs until server_request_stop() is called. Returns 0 on clean shutdown. */
int  server_run(const server_config_t *cfg);

/* Safe to call from any thread or from the console Ctrl+C handler. */
void server_request_stop(void);

#endif /* SERVER_H */
