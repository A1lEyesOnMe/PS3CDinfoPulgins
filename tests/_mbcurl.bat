@echo off
curl -sS -i --max-time 25 -x socks5h://127.0.0.1:7897 "https://musicbrainz.org/ws/2/discid/6SaIdKSZUTdB.juwMm1tIaS9Iew-?fmt=json&inc=release-groups&cdstubs=no" 2>&1
