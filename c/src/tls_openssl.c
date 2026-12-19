#include "tls.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/opensslv.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct tls_conn {
    int fd;
    SSL *ssl;
};

static SSL_CTX *g_ctx_verify = NULL;
static SSL_CTX *g_ctx_noverify = NULL;

static SSL_CTX *make_ctx(bool verify) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;
    SSL_CTX_set_mode(ctx, SSL_MODE_RELEASE_BUFFERS | SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
#ifdef TLS1_3_VERSION
    SSL_CTX_set_ciphersuites(ctx, "TLS_CHACHA20_POLY1305_SHA256:TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384");
#endif
    SSL_CTX_set_cipher_list(ctx, "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:HIGH:!aNULL:!MD5");
    if (verify) {
        SSL_CTX_set_default_verify_paths(ctx);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    } else {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    }
    return ctx;
}

bool tls_global_init(void) {
    SSL_library_init();
    if (!g_ctx_verify) g_ctx_verify = make_ctx(true);
    if (!g_ctx_noverify) g_ctx_noverify = make_ctx(false);
    return g_ctx_verify != NULL && g_ctx_noverify != NULL;
}

void tls_global_cleanup(void) {
    if (g_ctx_verify) { SSL_CTX_free(g_ctx_verify); g_ctx_verify = NULL; }
    if (g_ctx_noverify) { SSL_CTX_free(g_ctx_noverify); g_ctx_noverify = NULL; }
}

const char *tls_version_str(void) {
    return OPENSSL_VERSION_TEXT;
}

static bool set_nonblock(int fd, bool nb) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
}

static int wait_fd_cancel(int fd, short events, int timeout_ms, int cancel_fd) {
    struct pollfd pfds[2];
    int nfds = 1;
    pfds[0] = (struct pollfd){ .fd = fd, .events = events, .revents = 0 };
    if (cancel_fd >= 0) {
        pfds[1] = (struct pollfd){ .fd = cancel_fd, .events = POLLIN, .revents = 0 };
        nfds = 2;
    }
    while (1) {
        int r = poll(pfds, (nfds_t)nfds, timeout_ms);
        if (r > 0) {
            if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) return -1;
            if (pfds[0].revents & (POLLERR | POLLNVAL)) return -1;
            return 1;
        }
        if (r == 0) return 0;
        if (errno != EINTR) return -1;
    }
}

static tls_conn_t *tls_connect_family(const char *host, int port, bool verify_peer, int timeout_ms,
                                     int cancel_fd, int family) {
    if (!host || port <= 0) return NULL;
    if (!g_ctx_verify && !tls_global_init()) return NULL;

    uint64_t t_start = now_ms();
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    int gai_rc = getaddrinfo(host, port_str, &hints, &res);
    uint64_t t_dns = now_ms();
    if (gai_rc != 0 || !res) {
        LOG_RL(LOG_ERROR, log_rl_for(host), 60000, LT_NET, "DNS lookup failed for %s:%d", host, port);
        return NULL;
    }

    int fd = -1;
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    for (struct addrinfo *rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        set_nonblock(fd, true);
        int rc = connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) break;
        if (errno == EINPROGRESS) {
            int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 1);
            if (wait_fd_cancel(fd, POLLOUT, rem, cancel_fd) > 0) {
                int soerr = 0;
                socklen_t sl = sizeof(soerr);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) break;
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    uint64_t t_tcp = now_ms();
    if (fd < 0) {
        LOG_RL(LOG_ERROR, log_rl_for(host), 60000, LT_NET, "TCP connect failed to %s:%d", host, port);
        return NULL;
    }

    SSL_CTX *ctx = verify_peer ? g_ctx_verify : g_ctx_noverify;
    SSL *ssl = SSL_new(ctx);
    if (!ssl) { close(fd); return NULL; }
    SSL_set_fd(ssl, fd);

    struct in_addr v4;
    struct in6_addr v6;
    if (inet_pton(AF_INET, host, &v4) == 1 || inet_pton(AF_INET6, host, &v6) == 1) {
        if (verify_peer) X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host);
    } else {
        SSL_set_tlsext_host_name(ssl, host);
        if (verify_peer) SSL_set1_host(ssl, host);
    }

    while (1) {
        int r = SSL_connect(ssl);
        if (r == 1) break;
        int err = SSL_get_error(ssl, r);
        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if (rem <= 0 || (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)) {
            LOG_RL(LOG_ERROR, log_rl_for(host), 60000, LT_NET, "TLS handshake failed to %s:%d (ssl_err=%d)", host, port, err);
            SSL_free(ssl);
            close(fd);
            return NULL;
        }
        if (wait_fd_cancel(fd, (err == SSL_ERROR_WANT_WRITE) ? POLLOUT : POLLIN, rem, cancel_fd) <= 0) {
            LOG_RL(LOG_ERROR, log_rl_for(host), 60000, LT_NET, "TLS handshake cancelled/timeout to %s:%d", host, port);
            SSL_free(ssl);
            close(fd);
            return NULL;
        }
    }

    tls_conn_t *c = calloc(1, sizeof(tls_conn_t));
    if (!c) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
        close(fd);
        return NULL;
    }
    c->fd = fd;
    c->ssl = ssl;
    {
        uint64_t t_end = now_ms();
        LOGD(LT_NET, "TLS connected %s:%d in %llu ms (dns %llu, tcp %llu, handshake %llu)", host, port,
             (unsigned long long)(t_end - t_start), (unsigned long long)(t_dns - t_start),
             (unsigned long long)(t_tcp - t_dns), (unsigned long long)(t_end - t_tcp));
    }
    return c;
}

int tls_fd(const tls_conn_t *c) {
    return c ? c->fd : -1;
}

int tls_pending(const tls_conn_t *c) {
    return (c && c->ssl) ? SSL_pending(c->ssl) : 0;
}

bool tls_local_addr(const tls_conn_t *c, char *ip_out, size_t ip_cap, int *port_out) {
    if (!c || c->fd < 0) return false;
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (getsockname(c->fd, (struct sockaddr *)&ss, &len) != 0) return false;
    if (ss.ss_family == AF_INET) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ss;
        if (ip_out) inet_ntop(AF_INET, &sin->sin_addr, ip_out, (socklen_t)ip_cap);
        if (port_out) *port_out = ntohs(sin->sin_port);
        return true;
    }
    if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&ss;
        if (ip_out) inet_ntop(AF_INET6, &sin6->sin6_addr, ip_out, (socklen_t)ip_cap);
        if (port_out) *port_out = ntohs(sin6->sin6_port);
        return true;
    }
    return false;
}

int tls_wait_read(tls_conn_t *c, int timeout_ms, int cancel_fd) {
    if (!c) return -1;
    if (tls_pending(c) > 0) return 1;
    return wait_fd_cancel(c->fd, POLLIN, timeout_ms, cancel_fd);
}

int tls_read(tls_conn_t *c, void *buf, size_t len, bool *eof) {
    if (eof) *eof = false;
    if (!c || !c->ssl) return -1;
    int r = SSL_read(c->ssl, buf, (int)len);
    if (r > 0) return r;
    int err = SSL_get_error(c->ssl, r);
    if (err == SSL_ERROR_ZERO_RETURN || (r == 0 && err == SSL_ERROR_SYSCALL && errno == 0)) {
        if (eof) *eof = true;
        return 0;
    }
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) return 0;
    return -1;
}

bool tls_write_all(tls_conn_t *c, const void *buf, size_t len, int timeout_ms) {
    if (!c || !c->ssl) return false;
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    while (sent < len) {
        int r = SSL_write(c->ssl, p + sent, (int)(len - sent));
        if (r > 0) {
            sent += (size_t)r;
            continue;
        }
        int err = SSL_get_error(c->ssl, r);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return false;
        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if (rem <= 0) return false;
        if (wait_fd_cancel(c->fd, (err == SSL_ERROR_WANT_WRITE) ? POLLOUT : POLLIN, rem, -1) <= 0) {
            return false;
        }
    }
    return true;
}

void tls_close(tls_conn_t *c) {
    if (!c) return;
    if (c->ssl) {
        SSL_shutdown(c->ssl);
        SSL_free(c->ssl);
    }
    if (c->fd >= 0) close(c->fd);
    free(c);
}

tls_conn_t *tls_connect(const char *host, int port, bool verify_peer, int timeout_ms, int cancel_fd) {
    return tls_connect_family(host, port, verify_peer, timeout_ms, cancel_fd, AF_UNSPEC);
}

tls_conn_t *tls_connect_ipv4(const char *host, int port, bool verify_peer, int timeout_ms, int cancel_fd) {
    return tls_connect_family(host, port, verify_peer, timeout_ms, cancel_fd, AF_INET);
}
