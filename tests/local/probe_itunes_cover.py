"""Validate the iTunes cover path end-to-end from the dev machine.

The console cannot reach archive.org (r40 proved it), so the CAA chain is a
dead end on this network. iTunes is the alternative: one search request plus
one image request, both outside archive.org. Before spending a hardware round,
confirm the exact requests our C code makes actually yield a JPEG.
"""
import json
import ssl
import urllib.parse
import urllib.request

UA = "PS3CDInfo/1.0"

def get(url, timeout=25):
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.status, r.read()

artist, album = "Utada Hikaru", "Distance"
term = urllib.parse.quote_plus("%s %s" % (artist, album))
url = "https://itunes.apple.com/search?term=%s&entity=album&limit=1" % term
print("search:", url)

st, body = get(url)
print("  status", st, "bytes", len(body))
data = json.loads(body)
print("  resultCount", data.get("resultCount"))
if not data.get("resultCount"):
    raise SystemExit("no results")

res = data["results"][0]
art = res.get("artworkUrl100")
print("  collectionName:", (res.get("collectionName") or "")[:50])
print("  artworkUrl100 :", art)

if not art:
    raise SystemExit("no artworkUrl100")

art250 = art.replace("100x100bb", "250x250bb")
print("  -> 250:", art250)

st2, img = get(art250)
print("  image status", st2, "bytes", len(img), "magic", img[:4].hex())
if img[:2] == b"\xff\xd8":
    print("  OK: JPEG")
else:
    print("  !! not JPEG")
