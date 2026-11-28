import gzip, os, glob, hashlib

targets = []
for d in glob.glob('/var/lib/pacman/local/*/'):
    mp = os.path.join(d, 'mtree')
    try:
        txt = gzip.open(mp, 'rt', errors='replace').read()
    except Exception:
        continue
    for line in txt.splitlines():
        if not line.startswith('./') or ' size=' not in line or 'sha256digest=' not in line:
            continue
        f = line.split()
        path = f[0][2:]
        if path.startswith('.'):
            continue
        base = os.path.basename(path)
        if not (base.endswith('.so') or '.so.' in base or path.startswith('usr/bin/') or path.startswith('usr/libexec/')):
            continue
        size = int([x for x in f if x.startswith('size=')][0][5:])
        digest = [x for x in f if x.startswith('sha256digest=')][0][13:]
        targets.append(('/' + path, size, digest))

total = sum(t[1] for t in targets)
print('elf targets:', len(targets), 'bytes:', total)

bad = []
done = 0
for full, size, digest in targets:
    if not os.path.isfile(full) or os.path.islink(full):
        continue
    h = hashlib.sha256()
    try:
        with open(full, 'rb') as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b''):
                h.update(chunk)
    except OSError as e:
        bad.append(('READ', full, str(e)))
        continue
    done += 1
    if h.hexdigest() != digest:
        bad.append(('HASH', full, size, os.path.getsize(full)))

print('hashed:', done, 'bad:', len(bad))
for t in bad:
    print(*t)