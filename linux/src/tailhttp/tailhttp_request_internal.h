#pragma once

#include "tailhttp_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TAILHTTP_MAX_HEADER_BYTES  (64 * 1024)
#define TAILHTTP_MAX_BODY_BYTES    (4 * 1024 * 1024)
#define TAILHTTP_MAX_CONNS         64
#define TAILHTTP_KEEPALIVE_IDLE_MS 15000
#define TAILHTTP_INITIAL_IDLE_MS   30000
#define TAILHTTP_RECV_TIMEOUT_MS   30000
#define TAILHTTP_POLL_SLICE_MS     100
#define TAILHTTP_RECV_TIMED_OUT    (-2)

typedef enum {
    PARSE_OK = 0,
    PARSE_EOF = 1,
    PARSE_BAD_REQUEST = 2,
    PARSE_HEADER_TOO_LARGE = 3,
} parse_status_t;


int64_t tailhttp_monotonic_ms(void);
/* Returns 0 at the end of the connection, TAILHTTP_RECV_TIMED_OUT, or -1 on an error or a server stop. */
ssize_t tailhttp_recv_interruptible(tailhttp_conn_t *conn, void *buf, size_t len, int timeout_ms);
/* Returns buffered request bytes first and otherwise the same as tailhttp_recv_interruptible(). */
ssize_t tailhttp_recv_more(tailhttp_conn_t *conn, void *dst, size_t max_len, int timeout_ms);
bool tailhttp_connection_has_token(const tailhttp_req_t *req, const char *token);
void tailhttp_free_req(tailhttp_req_t *req);
parse_status_t tailhttp_parse_request_head(tailhttp_conn_t *conn, tailhttp_req_t *req);
