import json, sys, urllib.request

path = r'D:\PS3CDinfoPulgins\tests\_fetch_fuzzy.json'
d = json.load(open(path, encoding='utf-8'))
print('top keys:', list(d.keys()))
print('discid:', d.get('id'), 'sectors:', d.get('sectors'))
rels = d.get('releases', [])
print('releases:', len(rels))
for i, r in enumerate(rels):
    print('  #%d id=%s date=%s track-count=%s title=%s country=%s'
          % (i, r.get('id'), r.get('date'), r.get('track-count'),
             (r.get('title') or '')[:40], r.get('country')))
print()
print('release[0] 顶层键序:', list(rels[0].keys())[:12])
media = rels[0].get('media', [])
print('release[0].media[0] 键序:', list(media[0].keys())[:8] if media else None)
