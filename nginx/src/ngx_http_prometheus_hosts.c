/*
 * /etc/hosts for the outbound proxy and interception.
 *
 * nginx's resolver asks DNS only; the app behind the sidecar resolves through
 * glibc, which reads /etc/hosts first (Kubernetes hostAliases end up there).
 * Without this, a name the app reaches through /etc/hosts fails through the
 * proxy. The file is read once per configuration load (start, reload): a
 * lookup is a hash find, no file I/O and no DNS. A name in the file wins over
 * DNS, as for glibc: its first IPv4 address, else its first IPv6 one.
 */

#include <ngx_config.h>
#include <ngx_core.h>

#include "ngx_http_prometheus_hosts.h"


#define NGX_PROM_ETCHOSTS_MAX_SIZE  (16 * 1024 * 1024)
#define NGX_PROM_ETCHOSTS_NOMEM     ((ngx_prom_etchosts_addr_t *) NGX_CONF_ERROR)


static ngx_int_t ngx_prom_etchosts_line(ngx_conf_t *cf, ngx_hash_keys_arrays_t *ha,
    u_char *p, u_char *last);
static ngx_prom_etchosts_addr_t *ngx_prom_etchosts_addr(ngx_conf_t *cf, u_char *s,
    size_t len);


ngx_int_t
ngx_prom_etchosts_load(ngx_conf_t *cf, ngx_str_t *file, ngx_prom_etchosts_t *hosts)
{
    off_t                    size;
    u_char                  *buf, *p, *eol, *last;
    ssize_t                  n;
    ngx_fd_t                 fd;
    ngx_file_info_t          fi;
    ngx_hash_init_t          hinit;
    ngx_hash_keys_arrays_t   ha;

    ngx_memzero(hosts, sizeof(ngx_prom_etchosts_t));

    fd = ngx_open_file(file->data, NGX_FILE_RDONLY, NGX_FILE_OPEN, 0);

    if (fd == NGX_INVALID_FILE) {
        /* no hosts file: DNS only, as before */
        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, cf->log, ngx_errno,
                       "prometheus hosts: no \"%V\"", file);
        return NGX_OK;
    }

    if (ngx_fd_info(fd, &fi) == NGX_FILE_ERROR) {
        ngx_conf_log_error(NGX_LOG_WARN, cf, ngx_errno,
                           "prometheus_hosts: cannot stat \"%V\", ignored",
                           file);
        ngx_close_file(fd);
        return NGX_OK;
    }

    size = ngx_file_size(&fi);

    if (size <= 0 || size > NGX_PROM_ETCHOSTS_MAX_SIZE) {
        if (size > 0) {
            ngx_conf_log_error(NGX_LOG_WARN, cf, 0,
                               "prometheus_hosts: \"%V\" is over %d bytes, "
                               "ignored", file, NGX_PROM_ETCHOSTS_MAX_SIZE);
        }
        ngx_close_file(fd);
        return NGX_OK;
    }

    buf = ngx_pnalloc(cf->temp_pool, (size_t) size);
    if (buf == NULL) {
        ngx_close_file(fd);
        return NGX_ERROR;
    }

    n = ngx_read_fd(fd, buf, (size_t) size);
    ngx_close_file(fd);

    if (n <= 0) {
        ngx_conf_log_error(NGX_LOG_WARN, cf, ngx_errno,
                           "prometheus_hosts: cannot read \"%V\", ignored",
                           file);
        return NGX_OK;
    }

    ha.temp_pool = cf->temp_pool;
    ha.pool = cf->pool;

    if (ngx_hash_keys_array_init(&ha, NGX_HASH_SMALL) != NGX_OK) {
        return NGX_ERROR;
    }

    last = buf + n;

    for (p = buf; p < last; p = eol + 1) {
        eol = ngx_strlchr(p, last, '\n');
        if (eol == NULL) {
            eol = last;
        }

        if (ngx_prom_etchosts_line(cf, &ha, p, eol) != NGX_OK) {
            return NGX_ERROR;
        }
    }

    hosts->nnames = ha.keys.nelts;

    if (hosts->nnames == 0) {
        return NGX_OK;
    }

    hinit.hash = &hosts->hash;
    hinit.key = ngx_hash_key;
    hinit.max_size = ngx_max(512, hosts->nnames * 4);
    hinit.bucket_size = ngx_align(128, ngx_cacheline_size);
    hinit.name = "prometheus_hosts_hash";
    hinit.pool = cf->pool;
    hinit.temp_pool = NULL;

    if (ngx_hash_init(&hinit, ha.keys.elts, ha.keys.nelts) != NGX_OK) {
        return NGX_ERROR;
    }

    return NGX_OK;
}


/* "addr name [alias...] [# comment]" */
static ngx_int_t
ngx_prom_etchosts_line(ngx_conf_t *cf, ngx_hash_keys_arrays_t *ha, u_char *p,
    u_char *last)
{
    u_char                 *s, *hash;
    ngx_int_t               rc;
    ngx_str_t               name;
    ngx_uint_t              i;
    ngx_hash_key_t         *k;
    ngx_prom_etchosts_addr_t  *addr;
    ngx_prom_etchosts_name_t  *hn;

    hash = ngx_strlchr(p, last, '#');
    if (hash) {
        last = hash;
    }

    addr = NULL;

    for ( ;; ) {
        while (p < last && (*p == ' ' || *p == '\t' || *p == '\r')) {
            p++;
        }

        if (p == last) {
            return NGX_OK;
        }

        s = p;

        while (p < last && *p != ' ' && *p != '\t' && *p != '\r') {
            p++;
        }

        if (addr == NULL) {
            addr = ngx_prom_etchosts_addr(cf, s, p - s);
            if (addr == NULL) {
                return NGX_OK;      /* not an address: the line is skipped */
            }

            if (addr == NGX_PROM_ETCHOSTS_NOMEM) {
                return NGX_ERROR;
            }

            continue;
        }

        if (p - s > NGX_MAXHOSTNAMELEN) {
            continue;
        }

        /* a trailing dot names the same host */
        if (p - s > 1 && p[-1] == '.') {
            name.len = p - s - 1;
        } else {
            name.len = p - s;
        }

        name.data = ngx_pnalloc(cf->pool, name.len);
        if (name.data == NULL) {
            return NGX_ERROR;
        }

        ngx_strlow(name.data, s, name.len);

        hn = ngx_pcalloc(cf->pool, sizeof(ngx_prom_etchosts_name_t));
        if (hn == NULL) {
            return NGX_ERROR;
        }

        if (addr->sa.sockaddr.sa_family == AF_INET) {
            hn->v4 = addr;
        } else {
            hn->v6 = addr;
        }

        rc = ngx_hash_add_key(ha, &name, hn, NGX_HASH_READONLY_KEY);

        if (rc == NGX_ERROR) {
            return NGX_ERROR;
        }

        if (rc == NGX_OK) {
            continue;
        }

        /* NGX_BUSY: the name was seen; fill the family it lacks, first wins */
        k = ha->keys.elts;

        for (i = 0; i < ha->keys.nelts; i++) {
            if (k[i].key.len == name.len
                && ngx_strncmp(k[i].key.data, name.data, name.len) == 0)
            {
                hn = k[i].value;

                if (addr->sa.sockaddr.sa_family == AF_INET) {
                    if (hn->v4 == NULL) {
                        hn->v4 = addr;
                    }

                } else if (hn->v6 == NULL) {
                    hn->v6 = addr;
                }

                break;
            }
        }
    }
}


/* NULL: not an address (skipped); NGX_PROM_ETCHOSTS_NOMEM: out of memory */
static ngx_prom_etchosts_addr_t *
ngx_prom_etchosts_addr(ngx_conf_t *cf, u_char *s, size_t len)
{
    u_char                 *p;
    in_addr_t               in;
    ngx_prom_etchosts_addr_t  *a;
#if (NGX_HAVE_INET6)
    u_char                  in6[16];
#endif

    in = ngx_inet_addr(s, len);

#if (NGX_HAVE_INET6)
    if (in == INADDR_NONE && ngx_inet6_addr(s, len, in6) != NGX_OK) {
        return NULL;
    }
#else
    if (in == INADDR_NONE) {
        return NULL;
    }
#endif

    a = ngx_pcalloc(cf->pool, sizeof(ngx_prom_etchosts_addr_t));
    if (a == NULL) {
        return NGX_PROM_ETCHOSTS_NOMEM;
    }

    p = ngx_pnalloc(cf->pool, len + 2);
    if (p == NULL) {
        return NGX_PROM_ETCHOSTS_NOMEM;
    }

    a->text.data = p;

    if (in != INADDR_NONE) {
        a->sa.sockaddr_in.sin_family = AF_INET;
        a->sa.sockaddr_in.sin_addr.s_addr = in;
        a->socklen = sizeof(struct sockaddr_in);
        a->text.len = ngx_cpymem(p, s, len) - p;
        return a;
    }

#if (NGX_HAVE_INET6)
    a->sa.sockaddr_in6.sin6_family = AF_INET6;
    ngx_memcpy(a->sa.sockaddr_in6.sin6_addr.s6_addr, in6, 16);
    a->socklen = sizeof(struct sockaddr_in6);

    *p++ = '[';
    p = ngx_cpymem(p, s, len);
    *p++ = ']';
    a->text.len = p - a->text.data;
#endif

    return a;
}


ngx_prom_etchosts_addr_t *
ngx_prom_etchosts_find(ngx_prom_etchosts_t *hosts, u_char *name, size_t len)
{
    u_char                  low[NGX_MAXHOSTNAMELEN];
    ngx_uint_t              key;
    ngx_prom_etchosts_name_t  *hn;

    if (hosts == NULL || hosts->nnames == 0) {
        return NULL;
    }

    if (len > 1 && name[len - 1] == '.') {
        len--;
    }

    if (len == 0 || len > NGX_MAXHOSTNAMELEN) {
        return NULL;
    }

    key = ngx_hash_strlow(low, name, len);
    hn = ngx_hash_find(&hosts->hash, key, low, len);

    if (hn == NULL) {
        return NULL;
    }

    return hn->v4 ? hn->v4 : hn->v6;
}

