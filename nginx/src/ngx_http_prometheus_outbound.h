#ifndef NGX_HTTP_PROMETHEUS_OUTBOUND_H_INCLUDED_
#define NGX_HTTP_PROMETHEUS_OUTBOUND_H_INCLUDED_

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>


/*
 * Resolving a destination name the way the app's libc does: an IP literal,
 * then the hosts file, then DNS through resolv.conf's search list (in the
 * order ndots gives). The resolver is the request's location's.
 */

typedef struct ngx_prom_resolve_s  ngx_prom_resolve_t;

typedef void (*ngx_prom_resolved_pt)(ngx_prom_resolve_t *res);

struct ngx_prom_resolve_s {
    ngx_http_request_t        *request;
    ngx_str_t                  name;        /* as the app asked for it */
    in_port_t                  port;
    ngx_prom_resolved_pt       handler;
    void                      *data;

    ngx_sockaddr_t             sa;          /* with the port */
    socklen_t                  socklen;     /* 0: not resolved */

    ngx_uint_t                 next;        /* the next try */
    ngx_uint_t                 ncandidates; /* 1: started where one answered */
    ngx_resolver_ctx_t        *pending;
    ngx_uint_t                 cleanup;
};


/*
 * NGX_OK: answered now (a literal or the hosts file; socklen is set) and the
 * handler is not called. NGX_AGAIN: DNS; the handler is called when it's
 * done, successful (socklen) or not (0), possibly before this returns.
 * NGX_ERROR: out of memory.
 */
ngx_int_t ngx_prom_resolve(ngx_prom_resolve_t *res);


/* in ngx_http_prometheus_intercept.c: a CONNECT this location intercepts */
ngx_uint_t ngx_prom_intercept_connect_here(ngx_http_request_t *r);

/* in ngx_http_prometheus_connect10.c: HTTP/1.0 CONNECT on outbound */
ngx_int_t ngx_prom_connect10_postconf(ngx_conf_t *cf);
ngx_int_t ngx_prom_connect10_init_module(ngx_cycle_t *cycle);
ngx_int_t ngx_prom_connect10_post_read(ngx_http_request_t *r);

extern ngx_module_t  ngx_http_prometheus_outbound_module;

#endif /* NGX_HTTP_PROMETHEUS_OUTBOUND_H_INCLUDED_ */
