#ifndef NGX_HTTP_PROMETHEUS_HOSTS_H_INCLUDED_
#define NGX_HTTP_PROMETHEUS_HOSTS_H_INCLUDED_

#include <ngx_config.h>
#include <ngx_core.h>


/* one address of /etc/hosts, as a sockaddr (port 0) and as text */
typedef struct {
    ngx_sockaddr_t   sa;
    socklen_t        socklen;
    ngx_str_t        text;          /* "10.0.0.1", "[fd00::1]" */
} ngx_prom_etchosts_addr_t;


/* a name's addresses: the first IPv4 one, else the first IPv6 one, as glibc */
typedef struct {
    ngx_prom_etchosts_addr_t  *v4;
    ngx_prom_etchosts_addr_t  *v6;
} ngx_prom_etchosts_name_t;


typedef struct {
    ngx_hash_t       hash;
    ngx_uint_t       nnames;
} ngx_prom_etchosts_t;


ngx_int_t ngx_prom_etchosts_load(ngx_conf_t *cf, ngx_str_t *file,
    ngx_prom_etchosts_t *hosts);
ngx_prom_etchosts_addr_t *ngx_prom_etchosts_find(ngx_prom_etchosts_t *hosts,
    u_char *name, size_t len);

#endif /* NGX_HTTP_PROMETHEUS_HOSTS_H_INCLUDED_ */
