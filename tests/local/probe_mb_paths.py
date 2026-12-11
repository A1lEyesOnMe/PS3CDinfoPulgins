"""Check whether the real MusicBrainz API paths redirect.

r29 used the API root /ws/2/?fmt=json and got a 301. That may be a
trailing-slash artefact of the probe URL rather than something the real
lookups hit. This pins the status of every path the plugin actually uses,
without following redirects.
"""
import urllib.request
import urllib.error

HOST = "https://musicbrainz.org"

PATHS = [
    "/ws/2/?fmt=json",
    "/ws/2/",
    "/ws/2/discid/_3FG8UxpFq5658HvdEHAZAZ9Rwc-?fmt=json&inc=release-groups&cdstubs=no",
    "/ws/2/discid/-?fmt=json&inc=genres+release-groups&cdstubs=no&toc=1+13+225030+150+20597+43097+65647+87180+108350+136732+160397+184342+208640+230627+254567",
]


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        raise urllib.error.HTTPError(req.full_url, code, "REDIRECT", headers, fp)


opener = urllib.request.build_opener(NoRedirect)

for p in PATHS:
    url = HOST + p
    req = urllib.request.Request(url, headers={"User-Agent": "ps3-cdinfo-probe/1.0"})
    try:
        r = opener.open(req, timeout=20)
        print("%-3s %s" % (r.status, p))
    except urllib.error.HTTPError as e:
        print("%-3s %s  Location=%s" % (e.code, p, (e.headers.get("Location") or "")[:70]))
    except Exception as e:
        print("ERR %s  %s: %s" % (p, type(e).__name__, str(e)[:60]))
