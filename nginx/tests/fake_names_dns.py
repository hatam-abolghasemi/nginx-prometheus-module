#!/usr/bin/env python3
"""A DNS server that knows some names, for search_test.sh and sidecar_test.sh.

    fake_names_dns.py <port> <query log> <name> [<name> ...]

A query for one of the names is answered with 127.0.0.1 (A) or no address
(any other type); a name starting with "servfail" gets SERVFAIL; anything
else NXDOMAIN. Each query's name is appended to the log, one per line, so a
test can see what was asked and in which order. Port 53 binds 127.0.0.1.
"""
import socket
import sys

port, log = int(sys.argv[1]), sys.argv[2]
known = {n.lower().rstrip(".") for n in sys.argv[3:]}

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
sock.bind(("127.0.0.1", port))

while True:
    q, addr = sock.recvfrom(512)
    if len(q) < 12:
        continue
    labels, end = [], 12
    while end < len(q) and q[end] != 0:
        n = q[end]
        labels.append(q[end + 1:end + 1 + n].decode("ascii", "replace"))
        end += n + 1
    name = ".".join(labels).lower()
    question = q[12:end + 5]
    qtype = int.from_bytes(q[end + 1:end + 3], "big")

    with open(log, "a") as f:
        f.write(name + "\n")

    answer = b""
    if name.startswith("servfail"):
        flags, an = b"\x81\x82", 0
    elif name in known:
        flags, an = b"\x81\x80", 0
        if qtype == 1:
            an = 1
            answer = (b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x3c\x00\x04"
                      + socket.inet_aton("127.0.0.1"))
    else:
        flags, an = b"\x81\x83", 0

    counts = b"\x00\x01" + an.to_bytes(2, "big") + b"\x00\x00\x00\x00"
    sock.sendto(q[:2] + flags + counts + question + answer, addr)
