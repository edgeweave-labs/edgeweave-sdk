/* The TCP connection to the Hub, over whatever IP link is up. */
#include "ew_node_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_netif.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "weave_contract.h"

#define CONNECT_TIMEOUT_MS 5000
static int g_fd = -1;

int ew_net_init(void)
{
    static int done;

    if (!done) {
        const esp_err_t loop = esp_netif_init() == ESP_OK ? esp_event_loop_create_default() : ESP_FAIL;

        done = loop == ESP_OK || loop == ESP_ERR_INVALID_STATE;          /* INVALID_STATE: the board made the default loop already */
    }
    return done ? 0 : -1;
}

/* connect() with a limit; 0, or the errno. */
static int connect_within(int fd, const struct sockaddr *to, socklen_t len, int timeout_ms)
{
    const int flags = fcntl(fd, F_GETFL, 0);
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    fd_set wr;
    int err = 0;
    socklen_t el = sizeof(err);

    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (connect(fd, to, len) != 0) {
        if (errno != EINPROGRESS) {
            return errno;
        }
        FD_ZERO(&wr);
        FD_SET(fd, &wr);
        if (select(fd + 1, NULL, &wr, NULL, &tv) <= 0) {
            return ETIMEDOUT;
        }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0) {
            return errno;
        }
    }
    (void)fcntl(fd, F_SETFL, flags);
    return err;
}

int ew_tcp_open(const char *host, uint16_t port, ew_fail *why)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res = NULL;
    char service[8];
    int rc, fd, one = 1;

    why->step = WEAVE_FAILSTEP_HUB_CONNECT;
    snprintf(service, sizeof(service), "%u", (unsigned)port);
    rc = getaddrinfo(host, service, &hints, &res);
    if (rc != 0 || res == NULL) {
        why->code = WEAVE_FAILCODE_HUB_DNS;
        why->raw = rc;
        return -1;
    }
    fd = socket(res->ai_family, res->ai_socktype, 0);
    rc = fd < 0 ? errno : connect_within(fd, res->ai_addr, res->ai_addrlen, CONNECT_TIMEOUT_MS);
    freeaddrinfo(res);
    if (rc != 0) {
        if (fd >= 0) {
            close(fd);
        }
        why->code = rc == ECONNREFUSED || rc == ECONNRESET ? WEAVE_FAILCODE_HUB_REFUSED : rc == ETIMEDOUT ? WEAVE_FAILCODE_HUB_TIMEOUT : WEAVE_FAILCODE_OTHER;
        why->raw = rc;
        return -1;
    }
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    g_fd = fd;
    return 0;
}

int ew_tcp_send(const uint8_t *b, size_t n)
{
    while (n != 0u) {
        const int w = send(g_fd, b, n, 0);

        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

int ew_tcp_recv(uint8_t *buf, size_t cap, int timeout_ms)
{
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    fd_set rd;
    int r;

    FD_ZERO(&rd);
    FD_SET(g_fd, &rd);
    r = select(g_fd + 1, &rd, NULL, NULL, &tv);
    if (r == 0 || (r < 0 && errno == EINTR)) {
        return NODE_RECV_TIMEOUT;
    }
    if (r > 0) {
        r = recv(g_fd, buf, cap, 0);
        if (r < 0 && errno == EINTR) {
            return NODE_RECV_TIMEOUT;
        }
    }
    return r < 0 ? -1 : r;
}

void ew_tcp_close(void)
{
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
}
