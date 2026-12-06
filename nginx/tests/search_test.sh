#!/bin/sh
# Integration tests for resolv.conf's search list on the outbound leg
# (prometheus_outbound_resolve, prometheus_resolv_conf): a short name the
# app's libc finds through the search list ("orders" ->
# orders.shop.svc.cluster.local) is found through the proxy too, on every
# outbound path, trying the same names in the same order.
#
#   tests/search_test.sh <nginx binary> <ngx_http_prometheus_module.so>
#
# The DNS server (fake_names_dns.py) logs every query: the tests check what
# was asked, in which order, and that answers (negative ones too) are cached.
#
# Ports: 18090 (a target), 18091 (a TLS target), 13148 (the proxy), 13149
# (the intercepting proxy), 13150 (its TLS terminator), 15363 (DNS), 19170.

set -eu

NGINX=${1:?usage: $0 <nginx> <module.so>}
MODULE=${2:?usage: $0 <nginx> <module.so>}
case $NGINX in /*) ;; *) NGINX=$(pwd)/$NGINX ;; esac
case $MODULE in /*) ;; *) MODULE=$(pwd)/$MODULE ;; esac
HERE=$(cd "$(dirname "$0")" && pwd)

version=$("$NGINX" -v 2>&1 | sed -n 's#^nginx version: nginx/##p')
tunnel=""
if [ "$(echo "$version" | cut -d. -f1)" -gt 1 ] || [ "$(echo "$version" | cut -d. -f2)" -ge 31 ]; then
    tunnel=1
fi

PREFIX=$(mktemp -d)
dns=""
cleanup() {
    kill "$(cat "$PREFIX/nginx.pid" 2>/dev/null)" 2>/dev/null || true
    [ -n "$dns" ] && kill "$dns" 2>/dev/null || true
    [ -n "${KEEP:-}" ] || rm -rf "$PREFIX"
}
trap cleanup EXIT
mkdir -p "$PREFIX/logs" "$PREFIX/conf"
C=$PREFIX/conf
LOG=$PREFIX/queries

fails=0
pass() { printf 'ok    %s\n' "$1"; }
fail() { printf 'FAIL  %s\n' "$1"; fails=$((fails + 1)); }
is()   { if [ "$2" = "$3" ]; then pass "$1"; else fail "$1: got \"$2\", want \"$3\""; fi; }
has()  { if printf '%s\n' "$metrics" | grep -F -- "$2" > /dev/null; then pass "$1"; else fail "$1: no line with: $2"; fi; }

fresh()   { : > "$LOG"; }
queries() { tr '\n' ' ' < "$LOG" | sed 's/ $//'; }

: > "$LOG"
python3 "$HERE/fake_names_dns.py" 15363 "$LOG" \
    orders.shop.svc.cluster.local billing.pay.svc.cluster.local \
    ext.example.test fresh.example.test &
dns=$!

resolv() {
    cat > "$C/resolv.conf" <<EOF
# as Kubernetes writes it for a pod in "shop"
nameserver 192.0.2.1
search shop.svc.cluster.local svc.cluster.local cluster.local
options ndots:$1 timeout:1
EOF
}
resolv 5

ec() { openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes "$@" 2> /dev/null; }
ec -x509 -days 1 -subj /CN=intercept-ca -keyout "$C/ca.key" -out "$C/ca.crt"
ec -x509 -days 1 -subj /CN=public-ca -keyout "$C/pca.key" -out "$C/pca.crt"
ec -subj /CN=orders -keyout "$C/o.key" -out "$C/o.csr"
printf 'subjectAltName=DNS:orders,DNS:billing.pay\n' > "$C/ext"
openssl x509 -req -in "$C/o.csr" -CA "$C/pca.crt" -CAkey "$C/pca.key" \
    -CAcreateserial -days 1 -extfile "$C/ext" -out "$C/o.crt" 2> /dev/null

relay="" intercept=""
if [ -n "$tunnel" ]; then
    relay='if ($request_method = CONNECT) { tunnel_pass $prometheus_outbound_target; }'
    intercept='if ($request_method = CONNECT) { prometheus_intercept_connect tls=127.0.0.1:13150; }'
fi

conf() {
    cat > "$C/nginx.conf" <<EOF
load_module $MODULE;
pid $PREFIX/nginx.pid;
error_log $PREFIX/logs/error.log info;
worker_processes 1;
events { worker_connections 128; }
http {
    access_log off;
    prometheus_listen 127.0.0.1:19170;
    prometheus_hosts off;
    prometheus_resolv_conf $1;
    prometheus_intercept_ca $C/ca.crt $C/ca.key;
    prometheus_intercept_trusted $C/pca.crt;

    resolver 127.0.0.1:15363 ipv6=off valid=30s;
    resolver_timeout 2s;

    server { listen 127.0.0.1:18090; prometheus_record off; location / { return 200 "plain \$request_uri\n"; } }
    server {
        listen 127.0.0.1:18091 ssl;
        prometheus_record off;
        ssl_certificate $C/o.crt;
        ssl_certificate_key $C/o.key;
        location / { return 200 "tls \$request_uri\n"; }
    }

    server {
        listen 127.0.0.1:13148;
        prometheus_mode 1;
        prometheus_outbound_resolve on;
        location / {
            $relay
            proxy_pass http://\$prometheus_outbound_target\$request_uri;
            proxy_set_header Host \$http_host;
        }
    }

    server {
        listen 127.0.0.1:13149;
        prometheus_mode 1;
        prometheus_outbound_resolve on;
        location / {
            $intercept
            proxy_pass http://\$prometheus_outbound_target\$request_uri;
            proxy_set_header Host \$http_host;
        }
    }

    upstream prometheus_intercept_https { server 0.0.0.1; prometheus_intercept_origin 16; }

    server {
        listen 127.0.0.1:13150 ssl proxy_protocol;
        prometheus_mode 1;
        prometheus_intercept_resolve on;
        ssl_certificate data:\$prometheus_intercept_cert;
        ssl_certificate_key data:\$prometheus_intercept_key;
        proxy_ssl_server_name on;
        proxy_ssl_name \$host;
        proxy_ssl_verify on;
        proxy_ssl_trusted_certificate $C/pca.crt;
        location / {
            proxy_pass https://prometheus_intercept_https;
            proxy_http_version 1.1;
            proxy_set_header Connection "";
            proxy_set_header Host \$http_host;
        }
    }
}
EOF
}

reload() { "$NGINX" -p "$PREFIX" -c "$C/nginx.conf" -s reload; sleep 1; }

conf "$C/resolv.conf"
"$NGINX" -p "$PREFIX" -c "$C/nginx.conf"
sleep 0.5

# p / c <proxy port> <curl args>: the body's first line / the status code
p() { port=$1; shift; curl -s -m 8 --noproxy '' -x "http://127.0.0.1:$port" "$@" 2> /dev/null | sed -n 1p || true; }
c() { port=$1; shift; curl -s -m 8 --noproxy '' -x "http://127.0.0.1:$port" -o /dev/null -w '%{http_code}' "$@" 2> /dev/null || true; }

S=shop.svc.cluster.local

fresh
is "a short name, through the search list" "$(p 13148 http://orders:18090/a)" "plain /a"
is "  asked: the first search domain, found" "$(queries)" "orders.$S"

fresh
is "name.namespace: the second search domain" "$(p 13148 http://billing.pay:18090/b)" "plain /b"
is "  asked in libc's order" "$(queries)" "billing.pay.$S billing.pay.svc.cluster.local"

fresh
is "an external name under ndots: search first, then as is" "$(p 13148 http://ext.example.test:18090/c)" "plain /c"
is "  asked in libc's order" "$(queries)" "ext.example.test.$S ext.example.test.svc.cluster.local ext.example.test.cluster.local ext.example.test"

fresh
is "again" "$(p 13148 http://ext.example.test:18090/c2)" "plain /c2"
is "  from the cache, the misses too: nothing asked" "$(queries)" ""

fresh
is "an unknown name: 502" "$(c 13148 http://nohost:18090/)" "502"
is "  every try, then as is" "$(queries)" "nohost.$S nohost.svc.cluster.local nohost.cluster.local nohost"
grep -q 'prometheus outbound: could not resolve "nohost"' "$PREFIX/logs/error.log" \
    && pass "  logged" || fail "  not logged"

fresh
is "a server failure ends the search: 502" "$(c 13148 http://servfail:18090/)" "502"
is "  one try only, as libc" "$(queries)" "servfail.$S"

is "an IP: no DNS" "$(p 13148 http://127.0.0.1:18090/ip)" "plain /ip"

if [ -n "$tunnel" ]; then
    is "CONNECT relayed: a short name"  "$(p 13148 --cacert "$C/pca.crt" https://orders:18091/d)" "tls /d"
    is "intercepted: a short name"      "$(p 13149 --cacert "$C/ca.crt" https://orders:18091/e)" "tls /e"
    is "intercepted: name.namespace"    "$(p 13149 --cacert "$C/ca.crt" https://billing.pay:18091/f)" "tls /f"
    is "intercept relay (not TLS/h2)"   "$(p 13149 --proxytunnel http://orders:18090/g)" "plain /g"
    is "intercepted: unknown: 502"      "$(c 13149 --cacert "$C/ca.crt" https://nohost:18091/)" "502"
else
    echo "skip  CONNECT and interception need nginx 1.31+ (this is $version)"
fi

metrics=$(curl -s http://127.0.0.1:19170/metrics)
has "recorded with the name the app used" 'route="/a",status="200",host="orders",mode="1"'
[ -n "$tunnel" ] && has "intercepted: recorded with its name" 'route="/f",status="200",host="billing.pay",mode="1"'

# ndots:1: a name with a dot is tried as is first
resolv 1
reload
fresh
is "ndots:1: a dotted name" "$(p 13148 http://fresh.example.test:18090/h)" "plain /h"
is "  asked as is first" "$(queries)" "fresh.example.test"

# off: names as they are, as before
conf off
reload
fresh
is "prometheus_resolv_conf off: no search list: 502" "$(c 13148 http://orders:18090/)" "502"
is "  asked as is only" "$(queries)" "orders"

if grep -E '\[(alert|emerg|crit)\]' "$PREFIX/logs/error.log"; then
    fail "error.log has alert/emerg/crit lines"
fi

[ "$fails" -eq 0 ] || { echo "$fails failed"; exit 1; }
echo "all passed"
