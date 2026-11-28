import gzip, os, glob

bad = []
checked = 0
skipped = []

for d in glob.glob('/var/lib/pacman/local/*/'):
    mp = os.path.join(d, 'mtree')
    try:
        txt = gzip.open(mp, 'rt', errors='replace').read()
    except Exception:
        skipped.append(os.path.basename(d.rstrip('/')))
        continue
    for line in txt.splitlines():
        if not line.startswith('./') or ' size=' not in line:
            continue
        f = line.split()
        path = f[0][2:]
        if path.startswith('.'):
            continue
        if not path.startswith(('usr/', 'opt/', 'lib/', 'bin/', 'sbin/')):
            continue
        size = int([x for x in f if x.startswith('size=')][0][5:])
        full = '/' + path
        if not os.path.lexists(full):
            bad.append(('MISSING', full, size))
            continue
        checked += 1
        if os.path.isfile(full) and not os.path.islink(full):
            a = os.path.getsize(full)
            if a != size:
                bad.append(('SIZE', full, size, a))

print('checked:', checked, 'pkgs_without_mtree:', len(skipped), 'bad:', len(bad))
print('no-mtree pkgs:', ' '.join(sorted(skipped)))
for t in bad:
    print(*t)