#ifndef SCREENER_TLS_H
#define SCREENER_TLS_H

#include <stdbool.h>
#include <stddef.h>

typedef struct tls_conn tls_conn_t;

bool tls_global_init(void);
void tls_global_cleanup(void);
const char *tls_version_str(void);

tls_conn_t *tls_connect(const char *host, int port, bool verify_peer, int timeout_ms, int cancel_fd);
/* Same as tls_connect but resolves/connects over IPv4 only. The SIP stack
 * (Via/Contact, SDP, RTP) is IPv4-only, and Jio rejects an IPv6 Contact. */
tls_conn_t *tls_connect_ipv4(const char *host, int port, bool verify_peer, int timeout_ms, int cancel_fd);
int tls_fd(const tls_conn_t *c);
int tls_pending(const tls_conn_t *c);
bool tls_local_addr(const tls_conn_t *c, char *ip_out, size_t ip_cap, int *port_out);

/* Wait for readable data (or cancel_fd). Returns 1 readable, 0 timeout, -1 cancel/error. */
int tls_wait_read(tls_conn_t *c, int timeout_ms, int cancel_fd);

/* Returns >0 bytes read, 0 if EAGAIN/WANT_READ (or clean close if *eof=true), -1 on error. */
int tls_read(tls_conn_t *c, void *buf, size_t len, bool *eof);

/* Blocking with poll timeout up to timeout_ms; returns true if all len bytes written. */
bool tls_write_all(tls_conn_t *c, const void *buf, size_t len, int timeout_ms);

void tls_close(tls_conn_t *c);

#endif
