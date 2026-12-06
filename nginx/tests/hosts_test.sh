#!/bin/sh
# Integration tests for /etc/hosts on the outbound leg (prometheus_hosts):
# a name in the hosts file is reached through every outbound path the way the
# app's own lookup reaches it, with no DNS. The resolver here answers nothing,
# so whatever gets through was answered from the file.
#
#   tests/hosts_test.sh <nginx binary> <ngx_http_prometheus_module.so>
#
# Paths: plain HTTP (proxy_pass $prometheus_outbound_target), CONNECT relayed
# (tunnel_pass $prometheus_outbound_target), and with interception the
# terminator's destination and a tunnel that is neither TLS nor HTTP/2.
#
# Ports: 18080 (a target), 18081 (a TLS target), 13138 (the proxy),
# 13139 (the intercepting proxy), 13140 (its TLS terminator), 19160.

set -eu

NGINX=${1:?usage: $0 <nginx> <module.so>}
MODULE=${2:?usage: $0 <nginx> <module.so>}
case $NGINX in /*) ;; *) NGINX=$(pwd)/$NGINX ;; esac
case $MODULE in /*) ;; *) MODULE=$(pwd)/$MODULE ;; esac

version=$("$NGINX" -v 2>&1 | sed -n 's#^nginx version: nginx/##p')
tunnel=""
if [ "$(echo "$version" | cut -d. -f1)" -gt 1 ] || [ "$(echo "$version" | cut -d. -f2)" -ge 31 ]; then
    tunnel=1
fi

PREFIX=$(mktemp -d)
trap 'kill "$(cat "$PREFIX/nginx.pid" 2>/dev/null)" 2>/dev/null || true; [ -n "${KEEP:-}" ] || rm -rf "$PREFIX"' EXIT
mkdir -p "$PREFIX/logs" "$PREFIX/conf"
C=$PREFIX/conf

fails=0
pass() { printf 'ok    %s\n' "$1"; }
fail() { printf 'FAIL  %s\n' "$1"; fails=$((fails + 1)); }
is()   { if [ "$2" = "$3" ]; then pass "$1"; else fail "$1: got \"$2\", want \"$3\""; fi; }
has()  { if printf '%s\n' "$metrics" | grep -F -- "$2" > /dev/null; then pass "$1"; else fail "$1: no line with: $2"; fi; }

# the first address of a name wins; comments, blank lines, aliases, a bad line
cat > "$C/hosts" <<'EOF'
# a hosts file as Kubernetes writes it, plus hostAliases
127.0.0.1	localhost

not-an-ip	broken.test
127.0.0.1	svc.test	Alias.Test   # two names, mixed case
127.0.0.1	dup.test
10.255.255.1	dup.test
EOF

ec() { openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes "$@" 2> /dev/null; }
ec -x509 -days 1 -subj /CN=intercept-ca -keyout "$C/ca.key" -out "$C/ca.crt"
ec -x509 -days 1 -subj /CN=public-ca -keyout "$C/pca.key" -out "$C/pca.crt"
ec -subj /CN=svc.test -keyout "$C/o.key" -out "$C/o.csr"
printf 'subjectAltName=DNS:svc.test,DNS:alias.test,DNS:dup.test,DNS:nohost.test\n' > "$C/ext"
openssl x509 -req -in "$C/o.csr" -CA "$C/pca.crt" -CAkey "$C/pca.key" \
    -CAcreateserial -days 1 -extfile "$C/ext" -out "$C/o.crt" 2> /dev/null

relay="" intercept=""
if [ -n "$tunnel" ]; then
    relay='if ($request_method = CONNECT) { tunnel_pass $prometheus_outbound_target; }'
    intercept='if ($request_method = CONNECT) { prometheus_intercept_connect tls=127.0.0.1:13140; }'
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
    prometheus_listen 127.0.0.1:19160;
    prometheus_hosts $1;
    prometheus_intercept_ca $C/ca.crt $C/ca.key;
    prometheus_intercept_trusted $C/pca.crt;

    # answers nothing: a name gets through only from the hosts file
    resolver 127.0.0.1:1 ipv6=off;
    resolver_timeout 1s;

    server { listen 127.0.0.1:18080; prometheus_record off; location / { return 200 "plain \$request_uri\n"; } }
    server {
        listen 127.0.0.1:18081 ssl;
        prometheus_record off;
        ssl_certificate $C/o.crt;
        ssl_certificate_key $C/o.key;
        location / { return 200 "tls \$request_uri\n"; }
    }

    server {
        listen 127.0.0.1:13138;
        prometheus_mode 1;
        location / {
            $relay
            proxy_pass http://\$prometheus_outbound_target\$request_uri;
            proxy_set_header Host \$http_host;
        }
    }

    server {
        listen 127.0.0.1:13139;
        prometheus_mode 1;
        location / {
            $intercept
            proxy_pass http://\$prometheus_outbound_target\$request_uri;
            proxy_set_header Host \$http_host;
        }
    }

    upstream prometheus_intercept_https { server 0.0.0.1; prometheus_intercept_origin 16; }

    server {
        listen 127.0.0.1:13140 ssl proxy_protocol;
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

conf "$C/hosts"
"$NGINX" -p "$PREFIX" -c "$C/nginx.conf"
sleep 0.5

# p / c <proxy port> <curl args>: the body's first line / the status code
p() { port=$1; shift; px "$@"; }
c() { port=$1; shift; code "$@"; }
px()   { curl -s -m 5 --noproxy '' -x "http://127.0.0.1:$port" "$@" 2> /dev/null | sed -n 1p || true; }
code() { curl -s -m 5 --noproxy '' -x "http://127.0.0.1:$port" -o /dev/null -w '%{http_code}' "$@" 2> /dev/null || true; }

is "plain HTTP: a hosts name"                  "$(p 13138 http://svc.test:18080/a)"   "plain /a"
is "plain HTTP: an alias, any case"            "$(p 13138 http://ALIAS.test:18080/b)" "plain /b"
is "plain HTTP: a name's first address wins"   "$(p 13138 http://dup.test:18080/c)"   "plain /c"
is "plain HTTP: an IP still works"             "$(p 13138 http://127.0.0.1:18080/d)"  "plain /d"
is "plain HTTP: not in hosts goes to DNS: 502" "$(c 13138 http://nohost.test:18080/)" "502"
is "plain HTTP: a bad line is skipped: 502"    "$(c 13138 http://broken.test:18080/)" "502"

if [ -n "$tunnel" ]; then
    is "CONNECT relayed: a hosts name"   "$(p 13138 --cacert "$C/pca.crt" https://svc.test:18081/e)" "tls /e"
    is "CONNECT relayed: not in hosts"   "$(c 13138 --cacert "$C/pca.crt" https://nohost.test:18081/)" "000"
    is "intercepted: a hosts name"       "$(p 13139 --cacert "$C/ca.crt" https://svc.test:18081/f)" "tls /f"
    is "intercepted: an alias"           "$(p 13139 --cacert "$C/ca.crt" https://alias.test:18081/g)" "tls /g"
    is "intercepted: not in hosts: 502"  "$(c 13139 --cacert "$C/ca.crt" https://nohost.test:18081/)" "502"
    is "intercept relay (not TLS/h2): a hosts name" "$(p 13139 --proxytunnel http://svc.test:18080/h)" "plain /h"
else
    echo "skip  CONNECT and interception need nginx 1.31+ (this is $version)"
fi

metrics=$(curl -s http://127.0.0.1:19160/metrics)
has "the host label keeps the name"  'route="/a",status="200",host="svc.test",mode="1"'
[ -n "$tunnel" ] && has "intercepted: recorded with its name" 'route="/f",status="200",host="svc.test",mode="1"'

# a reload reads the file again
printf '127.0.0.1\tnew.test\n' >> "$C/hosts"
"$NGINX" -p "$PREFIX" -c "$C/nginx.conf" -s reload
sleep 1
is "reload: a name added to the file"  "$(p 13138 http://new.test:18080/i)" "plain /i"

# off: DNS only, as before
conf off
"$NGINX" -p "$PREFIX" -c "$C/nginx.conf" -s reload
sleep 1
is "prometheus_hosts off: DNS only"    "$(c 13138 http://svc.test:18080/)" "502"

# a missing file is not an error
conf "$C/no-such-hosts"
if "$NGINX" -p "$PREFIX" -c "$C/nginx.conf" -t > /dev/null 2>&1; then
    pass "a missing hosts file is fine"
else
    fail "a missing hosts file fails nginx -t"
fi

if grep -E '\[(alert|emerg|crit)\]' "$PREFIX/logs/error.log"; then
    fail "error.log has alert/emerg/crit lines"
fi

[ "$fails" -eq 0 ] || { echo "$fails failed"; exit 1; }
echo "all passed"
