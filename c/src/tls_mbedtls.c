#include "tls.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ssl.h>
#include <mbedtls/version.h>
#include <mbedtls/x509_crt.h>
#if MBEDTLS_VERSION_MAJOR >= 3
#include <psa/crypto.h>
#endif
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct tls_conn {
    int fd;
    mbedtls_ssl_context ssl;
    bool want_write;
};

static pthread_mutex_t g_rng_mu = PTHREAD_MUTEX_INITIALIZER;
static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_drbg;
static mbedtls_x509_crt g_cacert;
static mbedtls_ssl_config g_cfg_verify;
static mbedtls_ssl_config g_cfg_noverify;
static bool g_inited = false;
static bool g_ca_loaded = false;

static int locked_rng(void *ctx, unsigned char *out, size_t len) {
    (void)ctx;
    pthread_mutex_lock(&g_rng_mu);
    int r = mbedtls_ctr_drbg_random(&g_drbg, out, len);
    pthread_mutex_unlock(&g_rng_mu);
    return r;
}

static int net_send_cb(void *ctx, const unsigned char *buf, size_t len) {
    tls_conn_t *c = (tls_conn_t *)ctx;
    ssize_t r = send(c->fd, buf, len, 0);
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            c->want_write = true;
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        }
        return -1;
    }
    c->want_write = false;
    return (int)r;
}

static int net_recv_cb(void *ctx, unsigned char *buf, size_t len) {
    tls_conn_t *c = (tls_conn_t *)ctx;
    ssize_t r = recv(c->fd, buf, len, 0);
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }
        return -1;
    }
    return (int)r;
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

bool tls_global_init(void) {
    if (g_inited) return true;
#if MBEDTLS_VERSION_MAJOR >= 3
    if (psa_crypto_init() != PSA_SUCCESS) return false;
#endif
    mbedtls_entropy_init(&g_entropy);
    mbedtls_ctr_drbg_init(&g_drbg);
    mbedtls_x509_crt_init(&g_cacert);
    mbedtls_ssl_config_init(&g_cfg_verify);
    mbedtls_ssl_config_init(&g_cfg_noverify);

    const char *pers = "airfiber-screener";
    if (mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy,
                              (const unsigned char *)pers, strlen(pers)) != 0) {
        return false;
    }

    static const char *ca_paths[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/ssl/cert.pem",
    };
    for (size_t i = 0; i < sizeof(ca_paths) / sizeof(ca_paths[0]); i++) {
        if (access(ca_paths[i], R_OK) == 0 &&
            mbedtls_x509_crt_parse_file(&g_cacert, ca_paths[i]) >= 0) {
            g_ca_loaded = true;
            break;
        }
    }

    if (mbedtls_ssl_config_defaults(&g_cfg_verify, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0 ||
        mbedtls_ssl_config_defaults(&g_cfg_noverify, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        return false;
    }

    mbedtls_ssl_conf_rng(&g_cfg_verify, locked_rng, NULL);
    mbedtls_ssl_conf_rng(&g_cfg_noverify, locked_rng, NULL);
    if (g_ca_loaded) {
        mbedtls_ssl_conf_ca_chain(&g_cfg_verify, &g_cacert, NULL);
    }
    mbedtls_ssl_conf_authmode(&g_cfg_verify, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_authmode(&g_cfg_noverify, MBEDTLS_SSL_VERIFY_NONE);

    g_inited = true;
    return true;
}

void tls_global_cleanup(void) {
    if (!g_inited) return;
    mbedtls_ssl_config_free(&g_cfg_verify);
    mbedtls_ssl_config_free(&g_cfg_noverify);
    mbedtls_x509_crt_free(&g_cacert);
    mbedtls_ctr_drbg_free(&g_drbg);
    mbedtls_entropy_free(&g_entropy);
    g_inited = false;
    g_ca_loaded = false;
}

const char *tls_version_str(void) {
    return "mbedTLS " MBEDTLS_VERSION_STRING;
}

static tls_conn_t *tls_connect_family(const char *host, int port, bool verify_peer, int timeout_ms,
                                     int cancel_fd, int family) {
    if (!host || port <= 0) return NULL;
    if (!g_inited && !tls_global_init()) return NULL;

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

    tls_conn_t *c = calloc(1, sizeof(tls_conn_t));
    if (!c) { close(fd); return NULL; }
    c->fd = fd;
    mbedtls_ssl_init(&c->ssl);

    const mbedtls_ssl_config *cfg = verify_peer ? &g_cfg_verify : &g_cfg_noverify;
    if (mbedtls_ssl_setup(&c->ssl, cfg) != 0) {
        mbedtls_ssl_free(&c->ssl);
        close(fd);
        free(c);
        return NULL;
    }
    mbedtls_ssl_set_hostname(&c->ssl, host);
    mbedtls_ssl_set_bio(&c->ssl, c, net_send_cb, net_recv_cb, NULL);

    while (1) {
        int r = mbedtls_ssl_handshake(&c->ssl);
        if (r == 0) break;
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE
#ifdef MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS
            && r != MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS
#endif
            ) {
            LOG_RL(LOG_ERROR, log_rl_for(host), 60000, LT_NET, "TLS handshake failed to %s:%d (mbedtls=-0x%x)", host, port, -r);
            mbedtls_ssl_free(&c->ssl);
            close(fd);
            free(c);
            return NULL;
        }
        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if (rem <= 0 ||
            wait_fd_cancel(fd, (r == MBEDTLS_ERR_SSL_WANT_WRITE) ? POLLOUT : POLLIN, rem, cancel_fd) <= 0) {
            LOG_RL(LOG_ERROR, log_rl_for(host), 60000, LT_NET, "TLS handshake timeout/cancelled to %s:%d", host, port);
            mbedtls_ssl_free(&c->ssl);
            close(fd);
            free(c);
            return NULL;
        }
    }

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
    return c ? (int)mbedtls_ssl_get_bytes_avail(&c->ssl) : 0;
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
    if (!c) return -1;
    int r = mbedtls_ssl_read(&c->ssl, (unsigned char *)buf, len);
    if (r > 0) return r;
    if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
        if (eof) *eof = true;
        return 0;
    }
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
    return -1;
}

bool tls_write_all(tls_conn_t *c, const void *buf, size_t len, int timeout_ms) {
    if (!c) return false;
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    while (sent < len) {
        int r = mbedtls_ssl_write(&c->ssl, p + sent, len - sent);
        if (r > 0) {
            sent += (size_t)r;
            continue;
        }
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) return false;
        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if (rem <= 0) return false;
        if (wait_fd_cancel(c->fd, (r == MBEDTLS_ERR_SSL_WANT_WRITE) ? POLLOUT : POLLIN, rem, -1) <= 0) {
            return false;
        }
    }
    return true;
}

void tls_close(tls_conn_t *c) {
    if (!c) return;
    mbedtls_ssl_close_notify(&c->ssl);
    mbedtls_ssl_free(&c->ssl);
    if (c->fd >= 0) close(c->fd);
    free(c);
}

tls_conn_t *tls_connect(const char *host, int port, bool verify_peer, int timeout_ms, int cancel_fd) {
    return tls_connect_family(host, port, verify_peer, timeout_ms, cancel_fd, AF_UNSPEC);
}

tls_conn_t *tls_connect_ipv4(const char *host, int port, bool verify_peer, int timeout_ms, int cancel_fd) {
    return tls_connect_family(host, port, verify_peer, timeout_ms, cancel_fd, AF_INET);
}
