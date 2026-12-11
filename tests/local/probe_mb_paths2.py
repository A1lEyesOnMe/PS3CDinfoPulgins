"""Confirm the real discid lookup returns 200 with a proper UA and pacing.

The first probe saw 503 on /ws/2/discid/<id> and 400 on the fuzzy TOC form.
Both may be self-inflicted: MusicBrainz rate-limits anonymous clients to about
one request per second and the 400 sample TOC was malformed (12 offsets for a
13-track disc). This re-checks with correct spacing, a descriptive User-Agent,
and a well-formed TOC.
"""
import time
import urllib.request
import urllib.error

UA = "PS3CDInfo/1.0 ( https://github.com/ps3-cdinfo ; ps3cdinfo@example.com )"

# 13-track disc, 13 offsets + leadout, exactly what toc_format_query emits.
TOC = ("1+13+225030+150+20597+43097+65647+87180+108350+136732+160397"
       "+184342+208640+230627+254567+277330")

PATHS = [
    "/ws/2/discid/_3FG8UxpFq5658HvdEHAZAZ9Rwc-?fmt=json&inc=release-groups&cdstubs=no",
    "/ws/2/discid/-?fmt=json&inc=genres+release-groups&cdstubs=no&toc=" + TOC,
    "/ws/2/release/d86cb2dd-39f5-4e51-a886-c165a63df493?fmt=json&inc=artist-credits+recordings+genres",
]


def get(path):
    url = "https://musicbrainz.org" + path
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    try:
        with urllib.request.urlopen(req, timeout=25) as r:
            body = r.read(200)
            return r.status, len(body), body[:60]
    except urllib.error.HTTPError as e:
        return e.code, 0, (e.headers.get("Location") or b"")[:60] if hasattr(e, "headers") else b""
    except Exception as e:
        return -1, 0, ("%s" % type(e).__name__).encode()


for p in PATHS:
    code, n, head = get(p)
    print("%-4s %s" % (code, p[:78]))
    if code == 200:
        print("      %r" % head[:50])
    time.sleep(1.5)      # respect the anonymous 1 req/s limit
