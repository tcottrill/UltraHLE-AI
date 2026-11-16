# fix_ini.py [commit]: put the Shift-JIS section names back in Build\ULTRA.INI.
#
# The sections of Japanese ROMs are named by the raw bytes of the ROM header
# (half-width katakana, for example Choro Q 64 2). An editor that saves the
# file as UTF-8 turns those bytes into spaces: the sections stop matching and
# the games list shows the header bytes as garbage names at its top.
#
# Every line that has such bytes in the committed ini (HEAD, or the commit
# given) and differs in the file on disk is restored. All other edits stay.
# The file as it was is kept as Build\ULTRA.INI.bak.
import difflib, os, subprocess, sys

repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
path = os.path.join(repo, 'Build', 'ULTRA.INI')
commit = sys.argv[1] if len(sys.argv) > 1 else 'HEAD'
sys.stdout.reconfigure(errors='replace') # a console that has no katakana

def high(b):
    return sum(1 for c in b if c > 0x7f)

git = subprocess.run(['git', '-C', repo, 'show', commit + ':Build/ULTRA.INI'], capture_output=True)
if git.returncode:
    sys.exit('cannot read Build/ULTRA.INI of %s: %s' % (commit, git.stderr.decode('latin1').strip()))
good = git.stdout
work = open(path, 'rb').read()
print('%s: %d Shift-JIS bytes, file on disk: %d' % (commit, high(good), high(work)))

bom = work[:3] == b'\xef\xbb\xbf'
if bom:
    work = work[3:] # the emulator reads the ini as plain bytes
eol = b'\r\n' if work.count(b'\r\n') > work.count(b'\n') // 2 else b'\n'
gl = good.replace(b'\r\n', b'\n').split(b'\n')
wl = work.replace(b'\r\n', b'\n').split(b'\n')

restored = 0
for tag, i1, i2, j1, j2 in difflib.SequenceMatcher(None, gl, wl, autojunk=False).get_opcodes():
    if tag == 'equal' or not any(high(x) for x in gl[i1:i2]):
        continue
    if i2 - i1 != j2 - j1:
        print('not restored (lines added or removed here), line %d:' % (j1 + 1))
        for x in gl[i1:i2]:
            if high(x):
                print('   ', x.decode('cp932', 'replace'))
        continue
    for k in range(i2 - i1):
        if high(gl[i1 + k]) and gl[i1 + k] != wl[j1 + k]:
            print('line %d: %s' % (j1 + k + 1, gl[i1 + k].decode('cp932', 'replace')))
            wl[j1 + k] = gl[i1 + k]
            restored += 1

if not restored and not bom:
    print('nothing to restore')
else:
    with open(path + '.bak', 'wb') as f:
        f.write((b'\xef\xbb\xbf' if bom else b'') + work)
    out = eol.join(wl)
    with open(path, 'wb') as f:
        f.write(out)
    print('restored %d lines%s; the file has %d Shift-JIS bytes now (before: ULTRA.INI.bak)' % (
        restored, ', UTF-8 mark removed' if bom else '', high(out)))
