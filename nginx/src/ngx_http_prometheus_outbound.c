/*
 * The outbound proxy's destination names, resolved as the app would.
 *
 * The app behind the sidecar resolves through its libc: /etc/hosts first
 * (Kubernetes hostAliases), then DNS with resolv.conf's search list, so
 * "orders" is tried as "orders.<namespace>.svc.cluster.local" and so on.
 * nginx's resolver asks DNS for the name as it is. Without this, a call that
 * works from the app fails through the proxy: a hostAliases name, or a
 * Kubernetes service called by its short name.
 *
 *   prometheus_outbound_resolve on;        server, location: resolve the
 *                                          destination before proxy_pass /
 *                                          tunnel_pass, for
 *                                          $prometheus_outbound_target
 *   prometheus_hosts <file> | off;         http: the hosts file (/etc/hosts)
 *   prometheus_resolv_conf <file> | off;   http: where the search list and
 *                                          ndots come from (/etc/resolv.conf)
 *   $prometheus_outbound_target            the destination as address:port
 *                                          once resolved; else host[:port],
 *                                          a hosts-file name as its address
 *
 * Both files are read when the configuration loads (start, reload). The name
 * is tried as libc does: a name with a trailing dot as is; one with at least
 * ndots dots as is, then with each search domain; any other with each search
 * domain, then as is. Only "no such name" and "no address" move on to the
 * next try; a timeout or a server failure ends it, as for libc. nginx's
 * resolver caches answers but not "no such name": which try answered a name
 * is kept here, per worker, for the resolver's valid= (else 30s), so a name
 * found through the search list costs its misses once, not per request.
 * Interception resolves its destinations the same way (ngx_prom_resolve).
 */

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>

#include "ngx_http_prometheus_hosts.h"
#include "ngx_http_prometheus_outbound.h"


#define NGX_PROM_SEARCH_MAX   8
#define NGX_PROM_NDOTS_MAX    15
#define NGX_PROM_RESOLV_MAX   (64 * 1024)
#define NGX_PROM_HITS_MAX     1024


typedef struct {
    ngx_str_t                  hosts_file;  /* data NULL: /etc/hosts; "off" */
    ngx_prom_etchosts_t        hosts;
    ngx_str_t                  resolv_file; /* data NULL: /etc/resolv.conf */
    ngx_str_t                  search[NGX_PROM_SEARCH_MAX];
    ngx_uint_t                 nsearch;
    ngx_uint_t                 ndots;
} ngx_prom_outbound_main_conf_t;


typedef struct {
    ngx_flag_t                 resolve;
} ngx_prom_outbound_loc_conf_t;


typedef struct {
    ngx_prom_resolve_t         res;
    ngx_uint_t                 done;
} ngx_prom_outbound_ctx_t;


static ngx_int_t ngx_prom_outbound_add_variables(ngx_conf_t *cf);
static ngx_int_t ngx_prom_outbound_postconf(ngx_conf_t *cf);
static void *ngx_prom_outbound_create_main_conf(ngx_conf_t *cf);
static char *ngx_prom_outbound_init_main_conf(ngx_conf_t *cf, void *conf);
static void *ngx_prom_outbound_create_loc_conf(ngx_conf_t *cf);
static char *ngx_prom_outbound_merge_loc_conf(ngx_conf_t *cf, void *parent,
    void *child);


static ngx_command_t  ngx_prom_outbound_commands[] = {

    { ngx_string("prometheus_outbound_resolve"),
      NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_FLAG,
      ngx_conf_set_flag_slot,
      NGX_HTTP_LOC_CONF_OFFSET,
      offsetof(ngx_prom_outbound_loc_conf_t, resolve),
      NULL },

    { ngx_string("prometheus_hosts"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_TAKE1,
      ngx_conf_set_str_slot,
      NGX_HTTP_MAIN_CONF_OFFSET,
      offsetof(ngx_prom_outbound_main_conf_t, hosts_file),
      NULL },

    { ngx_string("prometheus_resolv_conf"),
      NGX_HTTP_MAIN_CONF|NGX_CONF_TAKE1,
      ngx_conf_set_str_slot,
      NGX_HTTP_MAIN_CONF_OFFSET,
      offsetof(ngx_prom_outbound_main_conf_t, resolv_file),
      NULL },

      ngx_null_command
};


static ngx_http_module_t  ngx_prom_outbound_module_ctx = {
    ngx_prom_outbound_add_variables,       /* preconfiguration */
    ngx_prom_outbound_postconf,            /* postconfiguration */
    ngx_prom_outbound_create_main_conf,    /* create main configuration */
    ngx_prom_outbound_init_main_conf,      /* init main configuration */
    NULL,                                  /* create server configuration */
    NULL,                                  /* merge server configuration */
    ngx_prom_outbound_create_loc_conf,     /* create location configuration */
    ngx_prom_outbound_merge_loc_conf       /* merge location configuration */
};


ngx_module_t  ngx_http_prometheus_outbound_module = {
    NGX_MODULE_V1,
    &ngx_prom_outbound_module_ctx,         /* module context */
    ngx_prom_outbound_commands,            /* module directives */
    NGX_HTTP_MODULE,                       /* module type */
    NULL,                                  /* init master */
    ngx_prom_connect10_init_module,        /* init module */
    NULL,                                  /* init process */
    NULL,                                  /* init thread */
    NULL,                                  /* exit thread */
    NULL,                                  /* exit process */
    NULL,                                  /* exit master */
    NGX_MODULE_V1_PADDING
};


/* ------------------------------------------ which try answered a name */

/*
 * Per worker: a name and the index of the try that answered it, when that
 * isn't the first. nginx's resolver doesn't keep "no such name", so without
 * this every request would ask the misses again.
 */
typedef struct {
    ngx_str_node_t             sn;
    ngx_queue_t                queue;
    time_t                     valid;
    ngx_uint_t                 index;
} ngx_prom_hit_t;


static ngx_rbtree_t       ngx_prom_hits;
static ngx_rbtree_node_t  ngx_prom_hits_sentinel;
static ngx_queue_t        ngx_prom_hits_lru;
static ngx_uint_t         ngx_prom_nhits;
static ngx_uint_t         ngx_prom_hits_ready;


static void
ngx_prom_hit_delete(ngx_prom_hit_t *hit)
{
    ngx_rbtree_delete(&ngx_prom_hits, &hit->sn.node);
    ngx_queue_remove(&hit->queue);
    ngx_free(hit);
    ngx_prom_nhits--;
}


static ngx_prom_hit_t *
ngx_prom_hit_find(ngx_str_t *name)
{
    uint32_t         hash;
    ngx_prom_hit_t  *hit;

    if (!ngx_prom_hits_ready) {
        ngx_rbtree_init(&ngx_prom_hits, &ngx_prom_hits_sentinel,
                        ngx_str_rbtree_insert_value);
        ngx_queue_init(&ngx_prom_hits_lru);
        ngx_prom_hits_ready = 1;
    }

    hash = ngx_crc32_short(name->data, name->len);
    hit = (ngx_prom_hit_t *) ngx_str_rbtree_lookup(&ngx_prom_hits, name, hash);

    if (hit && hit->valid < ngx_time()) {
        ngx_prom_hit_delete(hit);
        return NULL;
    }

    return hit;
}


static void
ngx_prom_hit_set(ngx_str_t *name, ngx_uint_t index, time_t ttl, ngx_log_t *log)
{
    ngx_queue_t     *q;
    ngx_prom_hit_t  *hit;

    hit = ngx_prom_hit_find(name);

    if (hit) {
        if (index == 0) {
            ngx_prom_hit_delete(hit);
            return;
        }

        hit->index = index;
        hit->valid = ngx_time() + ttl;
        ngx_queue_remove(&hit->queue);
        ngx_queue_insert_head(&ngx_prom_hits_lru, &hit->queue);
        return;
    }

    if (index == 0) {
        return;
    }

    if (ngx_prom_nhits >= NGX_PROM_HITS_MAX) {
        q = ngx_queue_last(&ngx_prom_hits_lru);
        ngx_prom_hit_delete(ngx_queue_data(q, ngx_prom_hit_t, queue));
    }

    hit = ngx_alloc(sizeof(ngx_prom_hit_t) + name->len, log);
    if (hit == NULL) {
        return;                     /* not kept: asked again next time */
    }

    hit->sn.str.data = (u_char *) (hit + 1);
    hit->sn.str.len = name->len;
    ngx_memcpy(hit->sn.str.data, name->data, name->len);
    hit->sn.node.key = ngx_crc32_short(name->data, name->len);
    hit->index = index;
    hit->valid = ngx_time() + ttl;

    ngx_rbtree_insert(&ngx_prom_hits, &hit->sn.node);
    ngx_queue_insert_head(&ngx_prom_hits_lru, &hit->queue);
    ngx_prom_nhits++;
}


/* ------------------------------------------------------------ resolution */

static void ngx_prom_resolve_query(ngx_prom_resolve_t *res);


static time_t
ngx_prom_resolve_ttl(ngx_prom_resolve_t *res)
{
    ngx_http_core_loc_conf_t  *clcf;

    clcf = ngx_http_get_module_loc_conf(res->request, ngx_http_core_module);

    if (clcf->resolver && clcf->resolver->valid) {
        return clcf->resolver->valid;
    }

    return 30;
}


static void
ngx_prom_resolve_finish(ngx_prom_resolve_t *res)
{
    if (res->socklen == 0) {
        if (res->ncandidates) {
            /* a remembered try that no longer answers: ask all next time */
            ngx_prom_hit_set(&res->name, 0, 0, res->request->connection->log);
        }

        ngx_log_error(NGX_LOG_ERR, res->request->connection->log, 0,
                      "prometheus outbound: could not resolve \"%V\"",
                      &res->name);
    }

    res->handler(res);
}


static void
ngx_prom_resolve_cleanup(void *data)
{
    ngx_prom_resolve_t  *res = data;

    if (res->pending) {
        ngx_resolve_name_done(res->pending);
        res->pending = NULL;
    }
}


/*
 * The i-th name to ask DNS for: libc's order. Returns 0 past the last one.
 */
static ngx_uint_t
ngx_prom_resolve_candidate(ngx_prom_resolve_t *res, ngx_uint_t i,
    ngx_str_t *out)
{
    u_char                         *p;
    ngx_str_t                      *name, *domain;
    ngx_uint_t                      dots, k, absolute_first;
    ngx_prom_outbound_main_conf_t  *omcf;

    omcf = ngx_http_get_module_main_conf(res->request,
                                         ngx_http_prometheus_outbound_module);
    name = &res->name;

    /* "name." is absolute: as is, only */
    if (name->data[name->len - 1] == '.' || omcf->nsearch == 0) {
        if (i > 0) {
            return 0;
        }

        *out = *name;
        return 1;
    }

    if (i > omcf->nsearch) {
        return 0;
    }

    dots = 0;

    for (k = 0; k < name->len; k++) {
        if (name->data[k] == '.') {
            dots++;
        }
    }

    absolute_first = (dots >= omcf->ndots);

    if (absolute_first ? i == 0 : i == omcf->nsearch) {
        *out = *name;
        return 1;
    }

    domain = &omcf->search[absolute_first ? i - 1 : i];

    if (name->len + 1 + domain->len > NGX_MAXHOSTNAMELEN) {
        out->len = 0;               /* too long: skipped */
        return 1;
    }

    p = ngx_pnalloc(res->request->pool, name->len + 1 + domain->len);
    if (p == NULL) {
        return 0;
    }

    out->data = p;
    p = ngx_cpymem(p, name->data, name->len);
    *p++ = '.';
    p = ngx_cpymem(p, domain->data, domain->len);
    out->len = p - out->data;

    return 1;
}


static void
ngx_prom_resolve_answer(ngx_resolver_ctx_t *ctx)
{
    ngx_uint_t           i, state;
    ngx_prom_resolve_t  *res;
    ngx_resolver_addr_t *a;

    res = ctx->data;
    res->pending = NULL;
    state = ctx->state;
    a = NULL;

    if (state == NGX_OK) {
        /* the first IPv4 answer, else the first IPv6 one */
        for (i = 0; i < ctx->naddrs; i++) {
            if (ctx->addrs[i].sockaddr->sa_family == AF_INET) {
                a = &ctx->addrs[i];
                break;
            }
        }

#if (NGX_HAVE_INET6)
        if (a == NULL) {
            for (i = 0; i < ctx->naddrs; i++) {
                if (ctx->addrs[i].sockaddr->sa_family == AF_INET6) {
                    a = &ctx->addrs[i];
                    break;
                }
            }
        }
#endif
    }

    if (a) {
        ngx_memcpy(&res->sa, a->sockaddr, a->socklen);
        res->socklen = a->socklen;
        ngx_inet_set_port(&res->sa.sockaddr, res->port);
    }

    ngx_resolve_name_done(ctx);

    if (a) {
        /* the try that answered (next was moved past it) */
        ngx_prom_hit_set(&res->name, res->next - 1, ngx_prom_resolve_ttl(res),
                         res->request->connection->log);
        res->handler(res);
        return;
    }

    /* no such name, or no address for it: the next try, as libc does */
    if (state == NGX_RESOLVE_NXDOMAIN || state == NGX_OK) {
        ngx_prom_resolve_query(res);
        return;
    }

    ngx_log_error(NGX_LOG_ERR, res->request->connection->log, 0,
                  "prometheus outbound: \"%V\": %s", &res->name,
                  ngx_resolver_strerror(state));

    ngx_prom_resolve_finish(res);
}


static void
ngx_prom_resolve_query(ngx_prom_resolve_t *res)
{
    ngx_str_t                  name;
    ngx_resolver_ctx_t        *ctx, temp;
    ngx_http_core_loc_conf_t  *clcf;

    do {
        if (!ngx_prom_resolve_candidate(res, res->next++, &name)) {
            ngx_prom_resolve_finish(res);
            return;
        }
    } while (name.len == 0);

    clcf = ngx_http_get_module_loc_conf(res->request, ngx_http_core_module);

    temp.name = name;
    ctx = ngx_resolve_start(clcf->resolver, &temp);

    if (ctx == NULL || ctx == NGX_NO_RESOLVER) {
        ngx_log_error(NGX_LOG_ERR, res->request->connection->log, 0,
                      "prometheus outbound: no resolver for \"%V\"",
                      &res->name);
        res->handler(res);
        return;
    }

    ctx->name = name;
    ctx->handler = ngx_prom_resolve_answer;
    ctx->data = res;
    ctx->timeout = clcf->resolver_timeout;

    res->pending = ctx;

    if (ngx_resolve_name(ctx) != NGX_OK) {
        /* ngx_resolve_name() has freed the context */
        res->pending = NULL;
        ngx_prom_resolve_finish(res);
    }
}


ngx_int_t
ngx_prom_resolve(ngx_prom_resolve_t *res)
{
    in_addr_t                       addr;
    ngx_str_t                       name;
    ngx_prom_hit_t                 *hit;
    ngx_pool_cleanup_t             *cln;
    ngx_prom_etchosts_addr_t       *h;
    ngx_prom_outbound_main_conf_t  *omcf;

    res->socklen = 0;
    res->next = 0;
    ngx_memzero(&res->sa, sizeof(ngx_sockaddr_t));

    if (res->name.len == 0 || res->name.len > NGX_MAXHOSTNAMELEN) {
        return NGX_OK;
    }

    /* an IP literal; IPv6 in brackets as a Host header has it */
    name = res->name;

    if (name.len > 2 && name.data[0] == '[' && name.data[name.len - 1] == ']') {
        name.data++;
        name.len -= 2;
    }

    addr = ngx_inet_addr(name.data, name.len);

    if (addr != INADDR_NONE) {
        res->sa.sockaddr_in.sin_family = AF_INET;
        res->sa.sockaddr_in.sin_addr.s_addr = addr;
        res->sa.sockaddr_in.sin_port = htons(res->port);
        res->socklen = sizeof(struct sockaddr_in);
        return NGX_OK;
    }

#if (NGX_HAVE_INET6)
    if (ngx_inet6_addr(name.data, name.len,
                       res->sa.sockaddr_in6.sin6_addr.s6_addr) == NGX_OK)
    {
        res->sa.sockaddr_in6.sin6_family = AF_INET6;
        res->sa.sockaddr_in6.sin6_port = htons(res->port);
        res->socklen = sizeof(struct sockaddr_in6);
        return NGX_OK;
    }
#endif

    if (name.len != res->name.len) {
        return NGX_OK;              /* "[...]" that isn't an address */
    }

    /* the hosts file, for the name as asked (libc's files backend) */
    omcf = ngx_http_get_module_main_conf(res->request,
                                         ngx_http_prometheus_outbound_module);

    h = ngx_prom_etchosts_find(&omcf->hosts, res->name.data, res->name.len);

    if (h) {
        ngx_memcpy(&res->sa, &h->sa, h->socklen);
        res->socklen = h->socklen;
        ngx_inet_set_port(&res->sa.sockaddr, res->port);
        return NGX_OK;
    }

    /* DNS, through the search list: from the try that answered last time */
    hit = ngx_prom_hit_find(&res->name);

    if (hit) {
        res->next = hit->index;
        res->ncandidates = 1;
        ngx_queue_remove(&hit->queue);
        ngx_queue_insert_head(&ngx_prom_hits_lru, &hit->queue);

    } else {
        res->ncandidates = 0;
    }

    if (!res->cleanup) {
        cln = ngx_pool_cleanup_add(res->request->pool, 0);
        if (cln == NULL) {
            return NGX_ERROR;
        }

        cln->handler = ngx_prom_resolve_cleanup;
        cln->data = res;
        res->cleanup = 1;
    }

    ngx_prom_resolve_query(res);

    return NGX_AGAIN;
}


/* ------------------------------------------------- the outbound server */

/* the port of a forward-proxied request: the request line's, else Host's */
static ngx_uint_t
ngx_prom_outbound_port(ngx_http_request_t *r)
{
    u_char           *p, *last;
    ngx_int_t         n;
    ngx_table_elt_t  *h;

#if (nginx_version >= 1031000)
    if (r->port) {
        return r->port;
    }
#endif

    h = r->headers_in.host;

    if (h == NULL || h->value.len == 0) {
        return 0;
    }

    last = h->value.data + h->value.len;

    for (p = last - 1; p >= h->value.data; p--) {
        if (*p == ':') {
            if (p + 1 == last) {
                return 0;
            }

            n = ngx_atoi(p + 1, last - p - 1);

            return (n > 0 && n < 65536) ? (ngx_uint_t) n : 0;
        }

        if (*p < '0' || *p > '9') {
            return 0;
        }
    }

    return 0;
}


static void
ngx_prom_outbound_resolved(ngx_prom_resolve_t *res)
{
    ngx_http_request_t       *r;
    ngx_prom_outbound_ctx_t  *ctx;

    r = res->request;
    ctx = res->data;
    ctx->done = 1;

    r->main->count--;
    ngx_http_core_run_phases(r);
}


static ngx_int_t
ngx_prom_outbound_handler(ngx_http_request_t *r)
{
    ngx_int_t                      rc;
    ngx_uint_t                     port;
    ngx_prom_outbound_ctx_t       *ctx;
    ngx_prom_outbound_loc_conf_t  *olcf;

    olcf = ngx_http_get_module_loc_conf(r, ngx_http_prometheus_outbound_module);

    if (!olcf->resolve || r != r->main) {
        return NGX_DECLINED;
    }

    /* an intercepted CONNECT: interception resolves what it connects to */
    if (ngx_prom_intercept_connect_here(r)) {
        return NGX_DECLINED;
    }

    ctx = ngx_http_get_module_ctx(r, ngx_http_prometheus_outbound_module);

    if (ctx) {
        if (!ctx->done) {
            return NGX_AGAIN;
        }

        return ctx->res.socklen ? NGX_DECLINED : NGX_HTTP_BAD_GATEWAY;
    }

    if (r->headers_in.server.len == 0) {
        return NGX_DECLINED;        /* nothing to resolve: as before */
    }

    port = ngx_prom_outbound_port(r);

    ctx = ngx_pcalloc(r->pool, sizeof(ngx_prom_outbound_ctx_t));
    if (ctx == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    ngx_http_set_ctx(r, ctx, ngx_http_prometheus_outbound_module);

    ctx->res.request = r;
    ctx->res.name = r->headers_in.server;
    ctx->res.port = (in_port_t) (port ? port : 80);
    ctx->res.handler = ngx_prom_outbound_resolved;
    ctx->res.data = ctx;

    r->main->count++;

    rc = ngx_prom_resolve(&ctx->res);

    if (rc == NGX_AGAIN) {
        /* answered from the cache or not, the handler runs the phases on */
        return NGX_DONE;
    }

    r->main->count--;

    if (rc == NGX_ERROR) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    ctx->done = 1;

    return ctx->res.socklen ? NGX_DECLINED : NGX_HTTP_BAD_GATEWAY;
}


/*
 * $prometheus_outbound_target: where a forward-proxied request goes, for
 * proxy_pass http://$prometheus_outbound_target$request_uri and
 * tunnel_pass $prometheus_outbound_target. Resolved here
 * (prometheus_outbound_resolve on): address:port. Otherwise host[:port] of
 * the request line, else of the Host header, a hosts-file name as its
 * address. Host, SNI and the metrics keep the name either way.
 */
static ngx_int_t
ngx_prom_outbound_target_variable(ngx_http_request_t *r,
    ngx_http_variable_value_t *v, uintptr_t data)
{
    u_char                         *p;
    ngx_str_t                       host;
    ngx_uint_t                      port;
    ngx_prom_outbound_ctx_t        *ctx;
    ngx_prom_etchosts_addr_t       *a;
    ngx_prom_outbound_main_conf_t  *omcf;

    ctx = ngx_http_get_module_ctx(r, ngx_http_prometheus_outbound_module);

    if (ctx && ctx->done && ctx->res.socklen) {
        p = ngx_pnalloc(r->pool, NGX_SOCKADDR_STRLEN);
        if (p == NULL) {
            return NGX_ERROR;
        }

        v->len = ngx_sock_ntop(&ctx->res.sa.sockaddr, ctx->res.socklen, p,
                               NGX_SOCKADDR_STRLEN, 1);
        v->data = p;
        v->valid = 1;
        v->no_cacheable = 0;
        v->not_found = 0;
        return NGX_OK;
    }

    host = r->headers_in.server;

    if (host.len == 0) {
        v->not_found = 1;
        return NGX_OK;
    }

    port = ngx_prom_outbound_port(r);

    omcf = ngx_http_get_module_main_conf(r, ngx_http_prometheus_outbound_module);

    a = ngx_prom_etchosts_find(&omcf->hosts, host.data, host.len);

    if (a) {
        host = a->text;
    }

    p = ngx_pnalloc(r->pool, host.len + sizeof(":65535") - 1);
    if (p == NULL) {
        return NGX_ERROR;
    }

    v->data = p;
    p = ngx_cpymem(p, host.data, host.len);

    if (port) {
        p = ngx_sprintf(p, ":%ui", port);
    }

    v->len = p - v->data;
    v->valid = 1;
    v->no_cacheable = 0;
    v->not_found = 0;

    return NGX_OK;
}


static ngx_int_t
ngx_prom_outbound_add_variables(ngx_conf_t *cf)
{
    ngx_http_variable_t  *var;

    static ngx_str_t  target = ngx_string("prometheus_outbound_target");

    var = ngx_http_add_variable(cf, &target, NGX_HTTP_VAR_NOCACHEABLE);
    if (var == NULL) {
        return NGX_ERROR;
    }

    var->get_handler = ngx_prom_outbound_target_variable;

    return NGX_OK;
}


static ngx_int_t
ngx_prom_outbound_postconf(ngx_conf_t *cf)
{
    ngx_http_handler_pt        *h;
    ngx_http_core_main_conf_t  *cmcf;

    cmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_core_module);

    h = ngx_array_push(&cmcf->phases[NGX_HTTP_PREACCESS_PHASE].handlers);
    if (h == NULL) {
        return NGX_ERROR;
    }

    *h = ngx_prom_outbound_handler;

    return ngx_prom_connect10_postconf(cf);
}


/* ----------------------------------------------------------- resolv.conf */

/* "search a b", "domain a" (the last of them wins), "options ndots:N" */
static void
ngx_prom_outbound_resolv_line(ngx_conf_t *cf,
    ngx_prom_outbound_main_conf_t *omcf, u_char *p, u_char *last)
{
    u_char      *s;
    size_t       len;
    ngx_int_t    n;
    ngx_uint_t   field, list;

    field = 0;
    list = 0;          /* 1: search, 2: domain, 3: options */

    for ( ;; ) {
        while (p < last && (*p == ' ' || *p == '\t' || *p == '\r')) {
            p++;
        }

        if (p == last || *p == '#' || *p == ';') {
            return;
        }

        s = p;

        while (p < last && *p != ' ' && *p != '\t' && *p != '\r') {
            p++;
        }

        len = p - s;

        if (field++ == 0) {
            if (len == 6 && ngx_strncmp(s, "search", 6) == 0) {
                list = 1;
                omcf->nsearch = 0;

            } else if (len == 6 && ngx_strncmp(s, "domain", 6) == 0) {
                list = 2;
                omcf->nsearch = 0;

            } else if (len == 7 && ngx_strncmp(s, "options", 7) == 0) {
                list = 3;

            } else {
                return;
            }

            continue;
        }

        if (list == 3) {
            if (len > 6 && ngx_strncmp(s, "ndots:", 6) == 0) {
                n = ngx_atoi(s + 6, len - 6);

                if (n != NGX_ERROR) {
                    omcf->ndots = ngx_min((ngx_uint_t) n, NGX_PROM_NDOTS_MAX);
                }
            }

            continue;
        }

        if (len > 1 && s[len - 1] == '.') {
            len--;
        }

        if (len == 0 || len >= NGX_MAXHOSTNAMELEN
            || omcf->nsearch == NGX_PROM_SEARCH_MAX
            || (list == 2 && field > 2))
        {
            continue;
        }

        omcf->search[omcf->nsearch].data = ngx_pnalloc(cf->pool, len);
        if (omcf->search[omcf->nsearch].data == NULL) {
            return;
        }

        ngx_strlow(omcf->search[omcf->nsearch].data, s, len);
        omcf->search[omcf->nsearch].len = len;
        omcf->nsearch++;
    }
}


static void
ngx_prom_outbound_resolv_load(ngx_conf_t *cf,
    ngx_prom_outbound_main_conf_t *omcf)
{
    u_char           *buf, *p, *eol, *last;
    ssize_t           n;
    ngx_fd_t          fd;

    fd = ngx_open_file(omcf->resolv_file.data, NGX_FILE_RDONLY, NGX_FILE_OPEN,
                       0);

    if (fd == NGX_INVALID_FILE) {
        return;                     /* no search list: names as they are */
    }

    buf = ngx_pnalloc(cf->temp_pool, NGX_PROM_RESOLV_MAX);
    if (buf == NULL) {
        ngx_close_file(fd);
        return;
    }

    n = ngx_read_fd(fd, buf, NGX_PROM_RESOLV_MAX);
    ngx_close_file(fd);

    if (n <= 0) {
        return;
    }

    last = buf + n;

    for (p = buf; p < last; p = eol + 1) {
        eol = ngx_strlchr(p, last, '\n');
        if (eol == NULL) {
            eol = last;
        }

        ngx_prom_outbound_resolv_line(cf, omcf, p, eol);
    }
}


/* ------------------------------------------------------------ the config */

static void *
ngx_prom_outbound_create_main_conf(ngx_conf_t *cf)
{
    /* the files: data NULL until their directive sets them */
    return ngx_pcalloc(cf->pool, sizeof(ngx_prom_outbound_main_conf_t));
}


static ngx_uint_t
ngx_prom_outbound_off(ngx_str_t *s)
{
    return s->len == 3 && ngx_strncmp(s->data, "off", 3) == 0;
}


static char *
ngx_prom_outbound_init_main_conf(ngx_conf_t *cf, void *conf)
{
    ngx_prom_outbound_main_conf_t  *omcf = conf;

    omcf->ndots = 1;                /* libc's default */

    if (omcf->hosts_file.data == NULL) {
        ngx_str_set(&omcf->hosts_file, "/etc/hosts");
    }

    if (!ngx_prom_outbound_off(&omcf->hosts_file)) {
        if (ngx_conf_full_name(cf->cycle, &omcf->hosts_file, 1) != NGX_OK) {
            return NGX_CONF_ERROR;
        }

        if (ngx_prom_etchosts_load(cf, &omcf->hosts_file, &omcf->hosts)
            != NGX_OK)
        {
            return NGX_CONF_ERROR;
        }
    }

    if (omcf->resolv_file.data == NULL) {
        ngx_str_set(&omcf->resolv_file, "/etc/resolv.conf");
    }

    if (!ngx_prom_outbound_off(&omcf->resolv_file)) {
        if (ngx_conf_full_name(cf->cycle, &omcf->resolv_file, 1) != NGX_OK) {
            return NGX_CONF_ERROR;
        }

        /* a C string: a literal, a config token or ngx_conf_full_name's */
        ngx_prom_outbound_resolv_load(cf, omcf);
    }

    return NGX_CONF_OK;
}


static void *
ngx_prom_outbound_create_loc_conf(ngx_conf_t *cf)
{
    ngx_prom_outbound_loc_conf_t  *conf;

    conf = ngx_palloc(cf->pool, sizeof(ngx_prom_outbound_loc_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    conf->resolve = NGX_CONF_UNSET;

    return conf;
}


static char *
ngx_prom_outbound_merge_loc_conf(ngx_conf_t *cf, void *parent, void *child)
{
    ngx_prom_outbound_loc_conf_t  *prev = parent;
    ngx_prom_outbound_loc_conf_t  *conf = child;

    ngx_conf_merge_value(conf->resolve, prev->resolve, 0);

    return NGX_CONF_OK;
}
