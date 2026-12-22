# loginsteps.py DIR...: the medians of a login's steps from logins.sh's journals, in ms
import re, statistics as st, sys
for d in sys.argv[1:]:
    s = {}; new = {}; S = []
    for l in open(d + '/journal'):
        t = float(l.split()[0]); m = re.search(r'sshd-session\[(\d+)\]: (.*)', l)
        if m:
            p = m[1]
            if 'Accepted' in m[2]: s[p] = {'acc': t}
            elif 'opened' in m[2] and p in s: s[p]['open'] = t
            elif 'closed' in m[2] and p in s:
                v = s.pop(p); v['closed'] = t
                if 'started' in v: S.append(v)
        elif 'New session' in l:
            q = [k for k in s if 'open' in s[k] and 'new' not in s[k]]
            if q: k = min(q, key=lambda k: s[k]['open']); s[k]['new'] = t; new[re.search(r"'?(c?\d+)'? of", l)[1]] = s[k]
        elif 'Started Session' in l:
            c = re.search(r'Started Session (\S+)', l)[1]
            if c in new: new[c]['started'] = t
    k = ['acc', 'open', 'new', 'started', 'closed']
    print(d, len(S), ' '.join('%s-%s %.0f' % (a, b, 1000 * st.median(v[b] - v[a] for v in S)) for a, b in zip(k, k[1:])))
