"""Ask 8.8.8.8 directly what archive.org really resolves to.

The console's hand-rolled resolver reported 65.49.26.98 for archive.org while
the host resolves 207.241.224.2. Either Google DNS genuinely answers with a
different node, or the hand-rolled parser mis-decodes the response (CNAME
chains and name compression are easy to get wrong). This queries the same
server the plugin queries and prints the raw answer sections.
"""
import random
import socket
import struct
import sys


def build_query(name):
    tid = random.randint(0, 0xFFFF)
    header = struct.pack(">HHHHHH", tid, 0x0100, 1, 0, 0, 0)
    q = b""
    for label in name.split("."):
        q += bytes([len(label)]) + label.encode()
    q += b"\x00" + struct.pack(">HH", 1, 1)
    return tid, header + q


def read_name(msg, off):
    labels = []
    jumped = False
    end = off
    seen = 0
    while True:
        if seen > 40:
            return "<loop>", end
        seen += 1
        if off >= len(msg):
            return "<oob>", end
        ln = msg[off]
        if ln & 0xC0 == 0xC0:
            ptr = ((ln & 0x3F) << 8) | msg[off + 1]
            if not jumped:
                end = off + 2
                jumped = True
            off = ptr
            continue
        if ln == 0:
            if not jumped:
                end = off + 1
            break
        labels.append(msg[off + 1:off + 1 + ln].decode("latin-1"))
        off += 1 + ln
    return ".".join(labels), end


def query(name, server="8.8.8.8"):
    tid, pkt = build_query(name)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(5)
    s.sendto(pkt, (server, 53))
    msg, _ = s.recvfrom(2048)
    s.close()
    rtid, flags, qd, an, ns, ar = struct.unpack(">HHHHHH", msg[:12])
    print("%s  tid_match=%s  qd=%d an=%d ns=%d ar=%d  rcode=%d"
          % (name, rtid == tid, qd, an, ns, ar, flags & 0xF))
    off = 12
    for _ in range(qd):
        _, off = read_name(msg, off)
        off += 4
    for i in range(an):
        nm, off = read_name(msg, off)
        rtype, rclass, ttl, rdlen = struct.unpack(">HHIH", msg[off:off + 10])
        off += 10
        rdata_off = off
        off += rdlen
        if rtype == 5:
            target, _ = read_name(msg, rdata_off)
            print("   AN%d CNAME  %s -> %s" % (i + 1, nm, target))
        elif rtype == 1:
            ip = ".".join(str(b) for b in msg[rdata_off:rdata_off + 4])
            print("   AN%d A      %s -> %s  (ttl=%d)" % (i + 1, nm, ip, ttl))
        else:
            print("   AN%d type=%-3d %s (rdlen=%d)" % (i + 1, rtype, nm, rdlen))


for host in ["archive.org", "coverartarchive.org", "musicbrainz.org"]:
    try:
        query(host)
    except Exception as e:
        print("%s ERR %s" % (host, e))
    print()
