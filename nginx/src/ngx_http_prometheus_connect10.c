/*
 * HTTP/1.0 CONNECT on the outbound proxy.
 *
 * nginx answers 405 to a CONNECT that is not HTTP/1.1, before any of the
 * configuration sees it (ngx_http_process_request_header). Clients that open
 * their tunnels with "CONNECT host:443 HTTP/1.0" (Python's http.client and
 * everything built on it, curl --proxy1.0, ...) then can't reach HTTPS
 * through the proxy at all.
 *
 * On a plain (not ssl) listener whose default server is outbound
 * (prometheus_mode 1 at server level), the first request line of each
 * connection is looked at as it is read. When it is
 * "CONNECT <target> HTTP/1.0", that "1.0" is read as "1.1", so nginx accepts
 * the tunnel. HTTP/1.1 requires a Host header and HTTP/1.0 clients often
 * send none (Python before 3.12): then "Host: <target>" is added, as an
 * HTTP/1.1 client sends it. Once the request is past nginx's checks
 * (post-read phase) both are undone: $request, $server_protocol and the
 * request's version are HTTP/1.0 again and $http_host is empty, as the client
 * sent them. A tunnel's keepalive and its "200 Connection Established" don't
 * depend on the version.
 *
 * Nothing else changes: other methods, other versions, a connection's later
 * requests and every other listener are read as before. Only bytes nginx has
 * not parsed yet are changed: a request that doesn't arrive contiguous in the
 * header buffer, or whose version digit came in an earlier read, is left
 * alone and nginx answers 405 as it did before this.
 */

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>

#include "ngx_http_prometheus.h"
#include "ngx_http_prometheus_outbound.h"


#define NGX_PROM_C10_LINE_MAX  8192


typedef struct {
    ngx_recv_pt   recv;        /* the connection's own */
    u_char       *start;       /* the first line's first byte; NULL: none yet */
    size_t        seen;
    u_char       *next;        /* the next header line's first byte */
    ngx_str_t     target;      /* host:port from the CONNECT line */
    unsigned      headers:1;   /* the line is patched: reading its headers */
    unsigned      host:1;      /* the client sent Host */
    unsigned      patched:1;
    unsigned      host_added:1;
} ngx_prom_c10_t;


static void ngx_prom_c10_init_connection(ngx_connection_t *c);
static ssize_t ngx_prom_c10_recv(ngx_connection_t *c, u_char *buf,
    size_t size);
static ngx_int_t ngx_prom_c10_line(ngx_prom_c10_t *st, u_char *buf,
    ssize_t *n, size_t size);
static ngx_int_t ngx_prom_c10_headers(ngx_prom_c10_t *st, u_char *buf,
    ssize_t *n, size_t size);
static ngx_prom_c10_t *ngx_prom_c10_state(ngx_connection_t *c);
static void ngx_prom_c10_mark(void *data);
static ngx_uint_t ngx_prom_c10_outbound(ngx_http_conf_ctx_t *ctx);
static ngx_uint_t ngx_prom_c10_listening(ngx_listening_t *ls);


/* postconfiguration: only where an outbound server is configured */
ngx_int_t
ngx_prom_connect10_postconf(ngx_conf_t *cf)
{
    ngx_uint_t                  i;
    ngx_http_handler_pt        *h;
    ngx_http_core_srv_conf_t  **cscfp;
    ngx_http_core_main_conf_t  *cmcf;

    cmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_core_module);
    cscfp = cmcf->servers.elts;

    for (i = 0; i < cmcf->servers.nelts; i++) {
        if (ngx_prom_c10_outbound(cscfp[i]->ctx)) {
            break;
        }
    }

    if (i == cmcf->servers.nelts) {
        return NGX_OK;
    }

    h = ngx_array_push(&cmcf->phases[NGX_HTTP_POST_READ_PHASE].handlers);
    if (h == NULL) {
        return NGX_ERROR;
    }

    *h = ngx_prom_connect10_post_read;

    return NGX_OK;
}


/* init module: the listening sockets exist now */
ngx_int_t
ngx_prom_connect10_init_module(ngx_cycle_t *cycle)
{
    ngx_uint_t        i;
    ngx_listening_t  *ls;

    ls = cycle->listening.elts;

    for (i = 0; i < cycle->listening.nelts; i++) {
        if (ls[i].handler == ngx_http_init_connection
            && ngx_prom_c10_listening(&ls[i]))
        {
            ls[i].handler = ngx_prom_c10_init_connection;
        }
    }

    return NGX_OK;
}


/* post-read: the version check is behind; HTTP/1.0 again */
ngx_int_t
ngx_prom_connect10_post_read(ngx_http_request_t *r)
{
    ngx_prom_c10_t  *st;

    if (r->method != NGX_HTTP_CONNECT || r != r->main) {
        return NGX_DECLINED;
    }

    st = ngx_prom_c10_state(r->connection);

    if (st == NULL || !st->patched) {
        return NGX_DECLINED;
    }

    st->patched = 0;

    if (st->host_added && r->headers_in.host) {
        r->headers_in.host->hash = 0;
        r->headers_in.host = NULL;
    }

    if (r->http_protocol.len == sizeof("HTTP/1.1") - 1
        && r->http_protocol.data[7] == '1')
    {
        r->http_protocol.data[7] = '0';
        r->http_minor = 0;
        r->http_version = NGX_HTTP_VERSION_10;
    }

    return NGX_DECLINED;
}


static void
ngx_prom_c10_init_connection(ngx_connection_t *c)
{
    ngx_prom_c10_t      *st;
    ngx_pool_cleanup_t  *cln;

    cln = ngx_pool_cleanup_add(c->pool, sizeof(ngx_prom_c10_t));

    if (cln != NULL) {
        st = cln->data;
        ngx_memzero(st, sizeof(ngx_prom_c10_t));
        st->recv = c->recv;

        cln->handler = ngx_prom_c10_mark;
        c->recv = ngx_prom_c10_recv;
    }

    ngx_http_init_connection(c);
}


/*
 * Reads as the connection's own recv, until the first request's header is
 * complete or known not to be an HTTP/1.0 CONNECT; then it steps aside for
 * good.
 */
static ssize_t
ngx_prom_c10_recv(ngx_connection_t *c, u_char *buf, size_t size)
{
    ssize_t                n;
    ngx_int_t              rc;
    ngx_prom_c10_t        *st;
    ngx_http_connection_t *hc;

    st = ngx_prom_c10_state(c);

    if (st == NULL) {
        c->recv = ngx_recv;
        return ngx_recv(c, buf, size);
    }

    n = st->recv(c, buf, size);

    if (n <= 0) {
        return n;
    }

    if (st->start == NULL) {
        /* the first read: in ngx_http_wait_request_handler, data is hc */
        hc = c->data;

        if (!ngx_prom_c10_outbound(hc->conf_ctx)) {
            c->recv = st->recv;
            return n;
        }

        st->start = buf;

    } else if (buf != st->start + st->seen) {
        /* moved to a larger buffer: not the short line looked for */
        c->recv = st->recv;
        return n;
    }

    st->seen += n;

    rc = st->headers ? ngx_prom_c10_headers(st, buf, &n, size)
                     : ngx_prom_c10_line(st, buf, &n, size);

    if (rc != NGX_AGAIN) {
        c->recv = st->recv;
    }

    return n;
}


/*
 * buf..buf+*n: this read, not parsed by nginx yet. NGX_OK: done;
 * NGX_DECLINED: not one, nothing changed; NGX_AGAIN: the header goes on.
 */
static ngx_int_t
ngx_prom_c10_line(ngx_prom_c10_t *st, u_char *buf, ssize_t *n, size_t size)
{
    u_char  *lf, *end, *p;
    size_t   len;

    static const u_char  method[] = "CONNECT ";
    static const u_char  version[] = " HTTP/1.0";

    len = ngx_min(st->seen, sizeof(method) - 1);

    if (ngx_strncmp(st->start, method, len) != 0) {
        return NGX_DECLINED;
    }

    lf = ngx_strlchr(st->start, st->start + st->seen, LF);

    if (lf == NULL) {
        return st->seen > NGX_PROM_C10_LINE_MAX ? NGX_DECLINED : NGX_AGAIN;
    }

    end = lf;

    if (end > st->start && end[-1] == CR) {
        end--;
    }

    if ((size_t) (end - st->start) < sizeof(method) - 1 + sizeof(version) - 1
        || ngx_strncmp(end - (sizeof(version) - 1), version,
                       sizeof(version) - 1) != 0)
    {
        return NGX_DECLINED;
    }

    if (end - 1 < buf) {
        /* the version digit was in an earlier read: nginx has parsed it */
        return NGX_DECLINED;
    }

    p = st->start + sizeof(method) - 1;
    while (*p == ' ') { p++; }

    if (p >= end - (sizeof(version) - 1)) {
        /* no target: nginx's own 400 */
        return NGX_DECLINED;
    }

    st->target.data = p;
    st->target.len = end - (sizeof(version) - 1) - p;

    end[-1] = '1';
    st->patched = 1;
    st->headers = 1;
    st->next = lf + 1;

    return ngx_prom_c10_headers(st, buf, n, size);
}


/* the header lines: is there a Host; if not, one before the empty line */
static ngx_int_t
ngx_prom_c10_headers(ngx_prom_c10_t *st, u_char *buf, ssize_t *n,
    size_t size)
{
    u_char  *p, *lf, *last;
    size_t   len;

    last = st->start + st->seen;

    for ( ;; ) {
        p = st->next;
        lf = ngx_strlchr(p, last, LF);

        if (lf == NULL) {
            return st->seen > NGX_PROM_C10_LINE_MAX ? NGX_DONE : NGX_AGAIN;
        }

        if (lf == p || (lf == p + 1 && *p == CR)) {
            break;
        }

        if (lf - p >= 5 && ngx_strncasecmp(p, (u_char *) "host:", 5) == 0) {
            st->host = 1;
        }

        st->next = lf + 1;
    }

    if (st->host) {
        return NGX_OK;
    }

    len = sizeof("Host: ") - 1 + st->target.len + sizeof(CRLF) - 1;

    if (p < buf || (size_t) *n + len > size) {
        /* the empty line is parsed already, or no room: it fails as 400 */
        return NGX_DONE;
    }

    ngx_memmove(p + len, p, last - p);

    p = ngx_cpymem(p, "Host: ", sizeof("Host: ") - 1);
    p = ngx_cpymem(p, st->target.data, st->target.len);
    *p++ = CR; *p = LF;

    *n += len;
    st->seen += len;
    st->host_added = 1;

    return NGX_OK;
}


static ngx_prom_c10_t *
ngx_prom_c10_state(ngx_connection_t *c)
{
    ngx_pool_cleanup_t  *cln;

    for (cln = c->pool->cleanup; cln; cln = cln->next) {
        if (cln->handler == ngx_prom_c10_mark) {
            return cln->data;
        }
    }

    return NULL;
}


/* only marks the state among the pool's cleanups */
static void
ngx_prom_c10_mark(void *data)
{
}


static ngx_uint_t
ngx_prom_c10_outbound(ngx_http_conf_ctx_t *ctx)
{
    ngx_http_prometheus_loc_conf_t  *plcf;

    plcf = ctx->loc_conf[ngx_http_prometheus_module.ctx_index];

    return plcf->mode.len == 1 && plcf->mode.data[0] == '1';
}


/* a plain listener with an outbound default server on any of its addresses */
static ngx_uint_t
ngx_prom_c10_listening(ngx_listening_t *ls)
{
    ngx_uint_t                 i;
    ngx_http_port_t           *port;
    ngx_http_addr_conf_t      *conf;
    ngx_http_in_addr_t        *sin;
#if (NGX_HAVE_INET6)
    ngx_http_in6_addr_t       *sin6;
#endif

    port = ls->servers;

    for (i = 0; i < port->naddrs; i++) {

        switch (ls->sockaddr->sa_family) {

#if (NGX_HAVE_INET6)
        case AF_INET6:
            sin6 = port->addrs;
            conf = &sin6[i].conf;
            break;
#endif

        default:
            sin = port->addrs;
            conf = &sin[i].conf;
            break;
        }

#if (NGX_HTTP_SSL)
        if (conf->ssl) {
            continue;
        }
#endif

        if (ngx_prom_c10_outbound(conf->default_server->ctx)) {
            return 1;
        }
    }

    return 0;
}
