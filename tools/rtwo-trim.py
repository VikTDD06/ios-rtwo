#!/usr/bin/env python3
"""Trim the iOS root so it fits in RAM on rtwo (English only, no bulky extras).

  rtwo-trim.py list OS_ROOT LIST LOCLIST
        NUL-separated paths of the IPSW OS volume: LIST for rsync --files-from,
        LOCLIST the .loctable files; prints the sizes
  rtwo-trim.py loctable OS_ROOT DST_ROOT LOCLIST
        write each LOCLIST file to DST_ROOT English-only (owner, mode, times kept)
  rtwo-trim.py prune ROOT
        delete PRUNE matches on the built image (room for runtime writes)
  rtwo-trim.py selftest

SystemOS (dyld shared cache) and AppOS are copied whole. See RULES for what goes.
"""
import fnmatch
import os
import plistlib
import sys

KEEP_LPROJ = ('en.lproj', 'en_*.lproj', 'English.lproj', 'Base.lproj')

# (reason, fnmatch pattern on the path relative to the volume root)
RULES = [
    ('other-language keyboard/dictionary data', 'System/Library/LinguisticData/RequiredAssets_[!e]*.bundle'),
    ('other-language keyboard/dictionary data', 'System/Library/LinguisticData/RequiredAssets_e[!n]*.bundle'),
    ('Siri voices, sharing animations, other assets', 'System/Library/PreinstalledAssetsV2'),
    ('apps installed on first boot', 'private/var/staged_system_apps'),
    ('restore firmware', 'usr/standalone'),
    ('ML models (photo/text analysis)', '*.weights'),
    ('videos', '*.mov'),
    ('TTS/media analysis data', 'System/Library/PrivateFrameworks/TextToSpeechMauiSupport.framework/*.dat'),
    ('TTS/media analysis data', 'System/Library/PrivateFrameworks/MediaAnalysis.framework/*.dat'),
    ('Health content', 'System/Library/Health/Assets'),
    ('watch faces', 'System/Library/NanoTimeKit'),
    ('Chinese font', 'System/Library/Fonts/LanguageSupport/PingFang.ttc'),
    ('Metal shaders (no GPU)', '*.metallib'),
]


# Second pass on the built image: its first build (2026-11-29) had 28 MB free.
PRUNE = [
    'System/Library/Assistant/*', '*espresso*', '*.mlmodelc/*', '*/Models/*', '*.msgpack', '*.mlmodel', '*.ktx',
    'System/Library/ScreenReader/*', 'System/Library/AccessibilityBundles/*',
    'System/Library/Fonts/*Hiragino*', 'System/Library/Fonts/*AppleSDGothicNeo*', 'System/Library/Fonts/LanguageSupport/*',
    'usr/share/tokenizer/ja/*', 'usr/share/tokenizer/zh*', 'usr/share/tokenizer/ko*',
    'System/Library/Carrier Bundles/*', 'System/Library/Health/*',
    'System/Library/PrivateFrameworks/CognitiveHealth.framework/*.sqlite',
    'System/Library/CoreServices/RawCameraSupport.bundle/*', 'Applications/AppStore.app/*',
]


def pruned(rel):
    return any(fnmatch.fnmatchcase(rel, p) for p in PRUNE)


def prune(root):
    n = freed = 0
    for base, _, files in os.walk(root):
        for name in files:
            path = os.path.join(base, name)
            if pruned(os.path.relpath(path, root).replace(os.sep, '/')):
                freed += os.lstat(path).st_size
                os.unlink(path)
                n += 1
    print(f'pruned {n} files, {freed >> 20} MiB')


def excluded(rel):
    """Reason to drop rel (a path relative to the volume root), or None."""
    name = rel.rsplit('/', 1)[-1]
    if name.endswith('.lproj') and not any(fnmatch.fnmatchcase(name, k) for k in KEEP_LPROJ):
        return 'other languages (.lproj)'
    for reason, pattern in RULES:
        if fnmatch.fnmatchcase(rel, pattern):
            return reason
    return None


def make_list(root, out, loc_out):
    keep, loc, dropped, total = [], [], {}, 0

    def tree_size(path):
        if not os.path.isdir(path) or os.path.islink(path):
            return os.lstat(path).st_size
        return sum(tree_size(os.path.join(path, n)) for n in os.listdir(path))

    def walk(rel):
        nonlocal total
        for entry in os.scandir(os.path.join(root, rel) if rel else root):
            child = f'{rel}/{entry.name}' if rel else entry.name
            reason = excluded(child)
            if reason:
                dropped[reason] = dropped.get(reason, 0) + tree_size(entry.path)
                continue
            if child.endswith('.loctable') and entry.is_file(follow_symlinks=False):
                loc.append(child)
                continue
            keep.append(child)
            if entry.is_dir(follow_symlinks=False):
                walk(child)
            else:
                total += entry.stat(follow_symlinks=False).st_size

    walk('')
    for path, names in ((out, keep), (loc_out, loc)):
        with open(path, 'wb') as f:
            f.write(b''.join(os.fsencode(p) + b'\0' for p in names))
    for reason, n in sorted(dropped.items(), key=lambda kv: -kv[1]):
        print(f'dropped {n >> 20:6d} MiB  {reason}')
    print(f'kept    {total >> 20:6d} MiB  in {len(keep)} entries + {len(loc)} .loctable (hard links counted each time)')


def english_only(table):
    return {k: v for k, v in table.items() if k.startswith('en') or k in ('Base', 'LocProvenance')}


def write_loctables(src_root, dst_root, loc_list):
    names = [os.fsdecode(n) for n in open(loc_list, 'rb').read().split(b'\0') if n]
    before = after = 0
    linked = {}  # source inode -> first destination (hard links stay links)
    for rel in names:
        src, dst = os.path.join(src_root, rel), os.path.join(dst_root, rel)
        st = os.stat(src)
        if st.st_ino in linked:
            os.link(linked[st.st_ino], dst)
            continue
        with open(src, 'rb') as f:
            data = f.read()
        table = plistlib.loads(data)
        small = english_only(table)
        if any(k.startswith('en') or k == 'Base' for k in small):  # else keep all
            data = plistlib.dumps(small, fmt=plistlib.FMT_BINARY)
        with open(dst, 'xb') as f:
            f.write(data)
        os.chown(dst, st.st_uid, st.st_gid)
        os.chmod(dst, st.st_mode & 0o7777)
        os.utime(dst, ns=(st.st_atime_ns, st.st_mtime_ns))
        linked[st.st_ino] = dst
        before, after = before + st.st_size, after + len(data)
    print(f'loctable: {len(names)} files, {before >> 20} MiB -> {after >> 20} MiB')


def selftest():
    drop = ['a/fr.lproj', 'System/Library/LinguisticData/RequiredAssets_de.bundle',
            'System/Library/LinguisticData/RequiredAssets_es.bundle', 'x/y.weights', 'usr/standalone']
    keep = ['a/en.lproj', 'a/en_GB.lproj', 'a/Base.lproj', 'System/Library/LinguisticData/RequiredAssets_en.bundle',
            'usr/libexec', 'System/Library/Fonts/Core']
    assert all(excluded(p) for p in drop), [p for p in drop if not excluded(p)]
    assert not any(excluded(p) for p in keep), [p for p in keep if excluded(p)]
    assert english_only({'en': 1, 'fr': 2, 'en_GB': 3, 'LocProvenance': 4}) == {'en': 1, 'en_GB': 3, 'LocProvenance': 4}
    assert pruned('System/Library/PrivateFrameworks/X.framework/Models/a.bin')
    assert pruned('System/Library/Assistant/a/b') and not pruned('System/Library/Fonts/Core/SFUI.ttf')
    assert not pruned('usr/libexec/locationd') and not pruned('System/Library/PrivateFrameworks/SFSymbols.framework/CoreGlyphs.bundle/Assets.car')
    print('selftest ok')


if __name__ == '__main__':
    if sys.argv[1:2] == ['list'] and len(sys.argv) == 5:
        make_list(*sys.argv[2:])
    elif sys.argv[1:2] == ['loctable'] and len(sys.argv) == 5:
        write_loctables(*sys.argv[2:])
    elif sys.argv[1:2] == ['prune'] and len(sys.argv) == 3:
        prune(sys.argv[2])
    elif sys.argv[1:] == ['selftest']:
        selftest()
    else:
        sys.exit(__doc__)
