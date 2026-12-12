#!/bin/sh
# Integration tests for the outbound leg: a forward proxy recorded as
# mode="1", plain HTTP and CONNECT (nginx 1.31+, the tunnel module).
#
#   tests/outbound_test.sh <nginx binary> <ngx_http_prometheus_module.so>
#
# Ports: 18060 (a target), 18061 (a TLS target), 13128 (the proxy), 13129
# (a tunnel that isn't outbound), 19150.

set -eu

NGINX=${1:?usage: $0 <nginx> <module.so>}
MODULE=${2:?usage: $0 <nginx> <module.so>}
case $NGINX in /*) ;; *) NGINX=$(pwd)/$NGINX ;; esac
case $MODULE in /*) ;; *) MODULE=$(pwd)/$MODULE ;; esac

PREFIX=$(mktemp -d)
trap 'kill "$(cat "$PREFIX/nginx.pid" 2>/dev/null)" 2>/dev/null || true; [ -n "${KEEP:-}" ] || rm -rf "$PREFIX"' EXIT
mkdir -p "$PREFIX/logs" "$PREFIX/conf"

fails=0
pass() { printf 'ok    %s\n' "$1"; }
fail() { printf 'FAIL  %s\n' "$1"; fails=$((fails + 1)); }
has()  { if printf '%s\n' "$metrics" | grep -qF -- "$2"; then pass "$1"; else fail "$1: no line with: $2"; fi; }

version=$("$NGINX" -v 2>&1 | sed -n 's#^nginx version: nginx/##p')
minor=$(echo "$version" | cut -d. -f2)
tunnel=""
[ "$(echo "$version" | cut -d. -f1)" -gt 1 ] || [ "$minor" -ge 31 ] && tunnel=1

openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=target \
    -keyout "$PREFIX/conf/k.pem" -out "$PREFIX/conf/c.pem" 2> /dev/null

connect=""
[ -n "$tunnel" ] && connect='if ($request_method = CONNECT) { tunnel_pass; }'

cat > "$PREFIX/conf/nginx.conf" <<EOF
load_module $MODULE;
pid $PREFIX/nginx.pid;
error_log $PREFIX/logs/error.log warn;
events { worker_connections 128; }
http {
    access_log off;
    log_format line '\$request \$status \$server_protocol [\$http_host]';
    prometheus_listen 127.0.0.1:19150;
    server { listen 127.0.0.1:18060; prometheus_record off; location / { return 200 "target\n"; } }
    server {
        listen 127.0.0.1:18061 ssl;
        prometheus_record off;
        ssl_certificate c.pem;
        ssl_certificate_key k.pem;
        location / { return 200 "tls\n"; }
    }
    server {
        listen 127.0.0.1:13128;
        server_name outbound;
        resolver 127.0.0.1:1 ipv6=off;
        prometheus_mode 1;
        access_log $PREFIX/logs/outbound.log line;
        location / {
            $connect
            proxy_pass http://\$http_host\$request_uri;
        }
    }
    server {
        listen 127.0.0.1:13129;
        resolver 127.0.0.1:1 ipv6=off;
        location / {
            $connect
        }
    }
}
EOF

"$NGINX" -p "$PREFIX" -c conf/nginx.conf
sleep 0.5

px() { curl -s --noproxy '' -x http://127.0.0.1:13128 "$@" || true; }

[ "$(px http://127.0.0.1:18060/orders/5)" = target ] && pass "plain HTTP through the proxy" || fail "plain HTTP"
[ -n "$tunnel" ] && { [ "$(px -k https://127.0.0.1:18061/a)" = tls ] && pass "HTTPS through the proxy" || fail "HTTPS"; }
[ -n "$tunnel" ] && px -o /dev/null https://127.0.0.1:1/ > /dev/null
metrics=$(curl -s http://127.0.0.1:19150/metrics)

has "plain HTTP is mode 1 with its route" 'nginx_http_requests_total{method="GET",route="/orders/$param",status="200",host="localhost",mode="1",protocol="http"} 1'
has "plain HTTP upstream time"           'nginx_http_upstream_response_time_seconds{method="GET",route="/orders/$param",status="200",host="localhost",mode="1"'
if [ -n "$tunnel" ]; then
    has "CONNECT: route is host:port"    'nginx_http_requests_total{method="CONNECT",route="localhost:18061",status="200",host="localhost",mode="1",protocol="tunnel"} 1'
    has "CONNECT refused: 502"           'method="CONNECT",route="localhost:1",status="502"'
else
    pass "CONNECT skipped: nginx $version has no tunnel module"
fi

# HTTP/1.0 CONNECT: nginx itself refuses it with 405; on outbound it tunnels
# and is logged as the client sent it
raw() {  # raw <port> <part>...: each part a write of its own; the status code
    python3 -c 'import socket,sys,time
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])))
for part in sys.argv[2:]:
    s.sendall(part.encode().decode("unicode_escape").encode())
    time.sleep(0.1)
print(s.makefile("rb").readline().split()[1].decode())' "$@" 2> /dev/null || echo none
}
if [ -n "$tunnel" ]; then
    [ "$(px --proxy1.0 127.0.0.1:13128 -k https://127.0.0.1:18061/a)" = tls ] \
        && pass "HTTP/1.0 CONNECT (curl --proxy1.0)" || fail "HTTP/1.0 CONNECT (curl --proxy1.0)"
    py=$(python3 -c 'import http.client,ssl
c = http.client.HTTPSConnection("127.0.0.1", 13128, context=ssl._create_unverified_context())
c.set_tunnel("127.0.0.1", 18061)
c.request("GET", "/a")
print(c.getresponse().read().decode().strip())' 2>&1 || true)
    [ "$py" = tls ] && pass "HTTP/1.0 CONNECT (Python http.client)" || fail "HTTP/1.0 CONNECT (Python): $py"
    grep -qx 'CONNECT 127.0.0.1:18061 HTTP/1.0 200 HTTP/1.0 \[127.0.0.1:18061\]' "$PREFIX/logs/outbound.log" \
        && pass "HTTP/1.0 CONNECT logged as HTTP/1.0" || fail "HTTP/1.0 CONNECT logged as HTTP/1.0"
    grep -qx 'CONNECT 127.0.0.1:18061 HTTP/1.1 200 HTTP/1.1 \[127.0.0.1:18061\]' "$PREFIX/logs/outbound.log" \
        && pass "HTTP/1.1 CONNECT logged as HTTP/1.1" || fail "HTTP/1.1 CONNECT logged as HTTP/1.1"
    [ "$(raw 13128 'CONNECT 127.0.0.1:18061 HTTP/1.0\r\n\r\n')" = 200 ] \
        && pass "HTTP/1.0 CONNECT without Host" || fail "HTTP/1.0 CONNECT without Host"
    [ "$(raw 13128 'CONNECT 127.0.0.1:18061 HTTP/1.0\r\n' 'User-Agent: py\r\n' '\r\n')" = 200 ] \
        && pass "HTTP/1.0 CONNECT without Host, in separate writes (Python 3.9)" \
        || fail "HTTP/1.0 CONNECT without Host, in separate writes (Python 3.9)"
    [ "$(grep -c '^CONNECT 127.0.0.1:18061 HTTP/1.0 200 HTTP/1.0 \[-\]$' "$PREFIX/logs/outbound.log")" = 2 ] \
        && pass "no Host is logged as no Host" || fail "no Host is logged as no Host"
    [ "$(raw 13128 'CONNECT 127.0.0.1:18061 HTTP/1.0\r\nHost: 127.0.0.1:18061\r\n\r\n')" = 200 ] \
        && pass "HTTP/1.0 CONNECT with Host" || fail "HTTP/1.0 CONNECT with Host"
    [ "$(raw 13128 'GET http://127.0.0.1:18060/ HTTP/1.0\r\nHost: 127.0.0.1:18060\r\n\r\n')" = 200 ] \
        && pass "HTTP/1.0 GET unchanged" || fail "HTTP/1.0 GET unchanged"
    [ "$(raw 13128 'CONNECT 127.0.0.1:18061 HTTP/1.2\r\n\r\n')" = 400 ] \
        && pass "CONNECT HTTP/1.2 unchanged (400)" || fail "CONNECT HTTP/1.2 unchanged (400)"
    [ "$(raw 13129 'CONNECT 127.0.0.1:18061 HTTP/1.1\r\nHost: 127.0.0.1:18061\r\n\r\n')" = 200 ] \
        && pass "a non-outbound tunnel: HTTP/1.1 CONNECT" || fail "a non-outbound tunnel: HTTP/1.1 CONNECT"
    [ "$(raw 13129 'CONNECT 127.0.0.1:18061 HTTP/1.0\r\nHost: 127.0.0.1:18061\r\n\r\n')" = 405 ] \
        && pass "a non-outbound tunnel: HTTP/1.0 CONNECT still 405" || fail "a non-outbound tunnel: HTTP/1.0 CONNECT still 405"
    metrics=$(curl -s http://127.0.0.1:19150/metrics)
    has "HTTP/1.0 CONNECTs recorded"     'nginx_http_requests_total{method="CONNECT",route="localhost:18061",status="200",host="localhost",mode="1",protocol="tunnel"} 6'
fi

# nginx itself (not the module) trips UBSan logging a refused CONNECT, in
# ngx_string.c; that one line is not counted
if grep -E '\[(emerg|alert|crit)\]|AddressSanitizer|runtime error' "$PREFIX/logs/error.log" \
   | grep -v 'src/core/ngx_string.c:[0-9]*:[0-9]*: runtime error: null pointer passed'; then
    fail "error log is clean"
else
    pass "error log is clean"
fi

echo
[ "$fails" -eq 0 ] && echo "all passed" || echo "$fails failed"
exit "$fails"
