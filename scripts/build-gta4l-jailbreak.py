#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the gta4l 18.7.12 rootless jailbreak addon and trust bundle.

The staged tree is Procursus rootless bootstrap 1900 + Sileo 2.5.1 +
TrollStore Lite 2.1.1 + ldid, written under /private/var/jb by the kernel
NGPUADD3 path.  NGPUADD2 GPU/Wi-Fi addons can be merged into the same output
with --extra-addon so one GpuAddon carries everything.  The trust bundle
appends the highest-ranked CodeDirectory CDHash of every arm64 Mach-O in the
bootstrap and the extra addons to the pinned 22H390 original modules.

Inputs are downloaded public artifacts kept outside the tracked tree:
  Procursus bootstrap 1900
  Sileo 2.5.1 (org.coolstar.sileo iphoneos-arm64)
  TrollStore Lite 2.1.1 (com.opa334.trollstorelite iphoneos-arm64)
  ldid v2.1.5-procursus7-new
  original 22H390 static+System trust bundle
"""
import argparse
import gzip
import hashlib
import io
import json
import lzma
import plistlib
import struct
import subprocess
import tarfile
import urllib.request
import uuid
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INPUTS = ROOT / 'out' / 'gta4l' / 'jb-18' / 'inputs'

PINS = {
    'bootstrap': {
        'url': 'https://apt.procurs.us/bootstraps/1900/bootstrap-iphoneos-arm64.tar.zst',
        'file': 'bootstrap-iphoneos-arm64.tar.zst',
        'size': 20772810,
        'sha256': '8354c3aa1ecdad8ebc47d9a76dfca6f830a2b757278068bd33b98bf1d638a9cb',
    },
    'sileo': {
        'url': 'https://github.com/Sileo/Sileo/releases/download/2.5.1/org.coolstar.sileo_2.5.1_iphoneos-arm64.deb',
        'file': 'org.coolstar.sileo_2.5.1_iphoneos-arm64.deb',
        'size': 2909972,
        'sha256': '8e3c90e5a7d32f4ca207a0ac30d3cfa8a13dca86a2b4e11cb3f9e5c68d7bc97a',
    },
    'trollstorelite': {
        'url': 'https://havoc.app/api/download/package/69cd95cc6779df9c5f279ab6/com.opa334.trollstorelite_2.1.1_iphoneos-arm64.deb',
        'file': 'trollstorelite_2.1.1_iphoneos-arm64.deb',
        'size': 212938,
        'sha256': '61ffce0715de3043abaf995c303a5975ecae87a406eff9219b15d7d0bba17b33',
    },
    'ldid': {
        'url': 'https://github.com/opa334/ldid/releases/download/v2.1.5-procursus7-new/ldid',
        'file': 'ldid',
        'size': 2630205,
        'sha256': 'b6aa4018e7ef3df9ee3fee5889d162649719109521c5a2136ca98a81fccdf52a',
    },
    'libkrw0_tfp0': {
        'url': 'https://apt.procurs.us/pool/main/iphoneos-arm64-rootless/1900/libkrw/libkrw0-tfp0_1.1.1-2_iphoneos-arm64.deb',
        'file': 'libkrw0-tfp0_1.1.1-2_iphoneos-arm64.deb',
        'size': 3924,
        'sha256': 'be27d936f73ee220160058cac7f7360988232da1053979ffaa7651a14f15ec80',
    },
    'ellekit': {
        'url': 'https://ellekit.space/pool/ellekit_1.2_iphoneos-arm64.deb',
        'file': 'ellekit_1.2_iphoneos-arm64.deb',
        'size': 331444,
        'sha256': 'e21dc91bdc1be193dc915daecfff45256239b4fe583a36861e662ab1f43906dc',
    },
    'preferenceloader': {
        'url': 'https://dhinakg.github.io/repo/pool/preferenceloader_2.2.8_iphoneos-arm64.deb',
        'file': 'preferenceloader_2.2.8_iphoneos-arm64.deb',
        'size': 19180,
        'sha256': 'a22e3a248ea18a6fae3ea0ae8f55f5f31f246cd63041cf3ed0c756c2046671dd',
    },
}
# Procursus prep_bootstrap.sh runs /var/jb/usr/libexec/firmware, which
# installs these virtual packages into dpkg status.  The builder skips
# prep_bootstrap.sh, so emit the same entries on the host.
VIRTUAL_PACKAGES = (
    ('firmware', '18.7.12', 'almost impressive Apple frameworks'),
    ('cy+os.ios', '18.7.12', 'virtual operating system dependency'),
    ('cy+cpu.arm64', '0', 'virtual CPU dependency'),
    ('cy+model.ipad', '7.11', 'virtual model dependency'),
    ('cy+kernel.darwin', '24.6.0', 'virtual kernel dependency'),
)
BASE_TRUST_SHA256 = 'f88df9c3b2fe529b49097a143ca53969a2de188ffbce6f3e6688693bbd740b74'
MAX_ENTRIES = 8192
MAX_NAME = 223
MAX_ADDON_BYTES = 64 << 20
TYPE_FILE = 1
TYPE_DIR = 2
TYPE_SYMLINK = 3
ALLOWED_NGPU_PREFIXES = ('addons/', 'daemons/', 'wallpaper/', 'xpc/', 'wifi-bin/',
                         'NativeAdrenoMetal.')
# The boot ramdisk loads at 0x41000000 and 80 MiB ends at the SMEM reservation
# 0x46000000; larger payloads abort to Samsung Download Mode.  Trim paths
# irrelevant to Sileo/TrollStore Lite so the addon fits the 80 MiB payload.
TRIM_PREFIXES = (
    'usr/share/locale/', 'usr/share/man/', 'usr/share/dict/',
    'usr/share/zoneinfo/', 'usr/share/info/', 'usr/share/vim/',
    'usr/share/emacs/', 'usr/share/aclocal/', 'usr/share/automake/',
    'usr/share/autoconf/', 'usr/share/zsh/', 'usr/share/doc/',
    'usr/share/terminfo/', 'usr/share/bash-completion/',
    'usr/share/examples/', 'usr/share/polkit-1/', 'usr/include/',
    'usr/lib/zsh/', 'usr/lib/bash/', 'usr/lib/ex/',
    'usr/libexec/sudo/', 'var/db/sudo/', 'var/run/sudo/',
    'etc/sudoers', 'Library/dpkg/info/zsh.', 'Library/dpkg/info/sudo.',
    'Library/dpkg/info/vim.',
)
TRIM_FILES = {
    'bin/bash', 'usr/bin/bash', 'bin/zsh', 'usr/bin/zsh',
    'usr/bin/sudo', 'usr/bin/sudoedit', 'usr/bin/sudoreplay',
    'usr/sbin/visudo', 'usr/sbin/sudo_logsrvd', 'usr/sbin/sudo_sendlog',
    'usr/bin/cvtsudoers', 'usr/bin/vi', 'usr/bin/ex-vi', 'usr/bin/ex',
    'usr/bin/vim', 'usr/bin/view', 'usr/bin/rview',
    # Non-essential coreutils/findutils/diffutils trimmed for 80 MiB payload
    # headroom across Linux and macOS Xcode kernel builds (reinstallable via Sileo).
    'usr/bin/vdir', 'usr/bin/dir', 'usr/bin/locate', 'usr/bin/updatedb',
    'usr/bin/ptx', 'usr/bin/csplit', 'usr/bin/tac', 'usr/bin/nl',
    'usr/bin/pr', 'usr/bin/factor', 'usr/bin/pax', 'usr/bin/sdiff',
    'usr/bin/diff3', 'usr/bin/shred', 'usr/bin/shuf', 'usr/bin/tsort',
    'usr/bin/numfmt', 'usr/bin/fmt', 'usr/bin/fold', 'usr/bin/join',
    'usr/bin/paste', 'usr/bin/comm', 'usr/bin/unexpand', 'usr/bin/expand',
    'usr/bin/od', 'usr/bin/b2sum', 'usr/bin/sum', 'usr/bin/dircolors',
    'usr/bin/pinky', 'usr/bin/users', 'usr/bin/who',
}
# TrollStore Lite calls chineseWifiFixup() before UIApplicationMain; the
# unsupported CoreTelephony policy call hung the full TrollStore on Gen151,
# so the 4-byte bl at 0x4580 is NOPed and the ad-hoc page hash/CDHash updated.
TROLLSTORE_MAIN = 'Applications/TrollStoreLite.app/TrollStoreLite'
TROLLSTORE_MAIN_SHA256 = '8a3f8b2e6614dc9f876540bc0ddc2994ef9071dfbb4c207b315d2781e0662a0d'
TROLLSTORE_PATCH_OFFSET = 0x4580
TROLLSTORE_PATCH_BEFORE = bytes.fromhex('97390094')
TROLLSTORE_PATCH_AFTER = bytes.fromhex('1f2003d5')


class JailbreakError(Exception):
    pass


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def pad8(data):
    return data + bytes(-len(data) % 8)


def fetch_input(name, path):
    path = Path(path)
    pin = PINS[name]
    if path.is_file():
        data = path.read_bytes()
        if len(data) == pin['size'] and sha256(data) == pin['sha256']:
            return data
        raise JailbreakError(f'{name}: existing file SHA-256/size mismatch ({path})')
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + '.partial')
    request = urllib.request.Request(
        pin['url'], headers={'User-Agent': 'UniXNU-gta4l-builder/1.0'})
    try:
        with urllib.request.urlopen(request, timeout=180) as response, tmp.open('wb') as out:
            while True:
                chunk = response.read(1 << 20)
                if not chunk:
                    break
                out.write(chunk)
        data = tmp.read_bytes()
        if len(data) != pin['size'] or sha256(data) != pin['sha256']:
            raise JailbreakError(
                f'{name}: downloaded file SHA-256/size mismatch '
                f'(got {len(data)} B {sha256(data)}, expected {pin["size"]} B {pin["sha256"]})')
        tmp.replace(path)
    finally:
        tmp.unlink(missing_ok=True)
    return data


def verify_input(name, path, fetch=False):
    path = Path(path)
    if fetch:
        return fetch_input(name, path)
    pin = PINS[name]
    data = path.read_bytes()
    if len(data) != pin['size'] or sha256(data) != pin['sha256']:
        raise JailbreakError(f'{name}: SHA-256/size mismatch ({path})')
    return data


def ar_members(data):
    if data[:8] != b'!<arch>\n':
        raise JailbreakError('not an ar archive')
    at = 8
    while at + 60 <= len(data):
        header = data[at:at + 60]
        try:
            name = header[:16].decode('ascii').strip().rstrip('/')
            size = int(header[48:58].decode('ascii').strip())
        except (UnicodeDecodeError, ValueError) as error:
            raise JailbreakError('bad ar header: ' + str(error))
        at += 60
        if size < 0 or at + size > len(data):
            raise JailbreakError('truncated ar member')
        yield name, data[at:at + size]
        at += size + (size & 1)


def open_tar_member(name, body):
    if name.endswith('.zst'):
        raw = subprocess.run(['zstd', '-dc'], input=body,
                             capture_output=True, check=True).stdout
    elif name.endswith('.xz'):
        raw = lzma.decompress(body)
    elif name.endswith('.gz'):
        raw = gzip.decompress(body)
    else:
        raw = body
    return tarfile.open(fileobj=io.BytesIO(raw), mode='r:*')


def safe_rel(name):
    name = name.lstrip('./') if name in ('.', './') else name
    if name.startswith('./'):
        name = name[2:]
    if not name or name.startswith('/'):
        raise JailbreakError('unsafe archive path: ' + name)
    parts = name.split('/')
    if any(part in ('', '.', '..') for part in parts):
        raise JailbreakError('unsafe archive path: ' + name)
    return name


def add_entry(entries, name, kind, mode, data=b'', uid=0, gid=0,
              packed=None, size=None, keep=False):
    if kind not in (TYPE_FILE, TYPE_DIR, TYPE_SYMLINK):
        raise JailbreakError(f'bad type for {name}')
    if not name or name.startswith('/'):
        raise JailbreakError('unsafe addon path: ' + name)
    parts = name.split('/')
    if any(part in ('', '.', '..') for part in parts):
        raise JailbreakError('unsafe addon path: ' + name)
    if len(name.encode()) > MAX_NAME:
        raise JailbreakError('addon path too long: ' + name)
    if name == 'jb' and kind != TYPE_DIR:
        raise JailbreakError('jb root must be a directory')
    if kind == TYPE_DIR:
        if data or packed is not None or size not in (None, 0):
            raise JailbreakError('directory carries data: ' + name)
        data = b''
        size = 0
        packed = 0
    elif kind == TYPE_SYMLINK:
        if packed is not None or size not in (None, len(data)):
            raise JailbreakError('symlink data mismatch: ' + name)
        size = len(data)
        packed = len(data)
    else:
        if packed is None:
            if size not in (None, len(data)):
                raise JailbreakError('file data mismatch: ' + name)
            size = len(data)
            packed = zlib.compress(data, 9)
            if not keep:
                data = b''
        elif data:
            raise JailbreakError('file has both packed and raw data: ' + name)
        elif size is None:
            raise JailbreakError('packed file lacks size: ' + name)
    if mode & ~0o7777:
        raise JailbreakError(f'bad mode {mode:o} for {name}')
    if uid > 0xffffffff or gid > 0xffffffff:
        raise JailbreakError('bad uid/gid for ' + name)
    if name in entries:
        old = entries[name]
        if old['type'] == TYPE_DIR and kind == TYPE_DIR:
            return
        raise JailbreakError('duplicate addon path: ' + name)
    entries[name] = {
        'name': name, 'type': kind, 'mode': mode, 'uid': uid, 'gid': gid,
        'size': size, 'packed': packed, 'data': data,
    }


def signature_cdhash(signature, label):
    if len(signature) < 12:
        raise JailbreakError('truncated signature: ' + label)
    smagic, slength, entries = struct.unpack_from('>III', signature, 0)
    if smagic != 0xfade0cc0 or slength > len(signature) or entries > 256:
        raise JailbreakError('unexpected signature superblob: ' + label)
    priority = {1: 1, 3: 2, 2: 3, 4: 4}
    digests = {1: hashlib.sha1, 2: hashlib.sha256, 3: hashlib.sha256, 4: hashlib.sha384}
    sizes = {1: 20, 2: 32, 3: 20, 4: 48}
    best = None
    seen = set()
    for index in range(entries):
        slot, start = struct.unpack_from('>II', signature, 12 + index * 8)
        if start + 8 > len(signature):
            raise JailbreakError('truncated signature index: ' + label)
        cmagic, length = struct.unpack_from('>II', signature, start)
        if cmagic != 0xfade0c02:
            continue
        if length < 44 or start + length > len(signature):
            raise JailbreakError('truncated CodeDirectory: ' + label)
        directory = signature[start:start + length]
        hashsize, hashtype = struct.unpack_from('4B', directory, 36)[:2]
        if hashsize != sizes.get(hashtype):
            continue
        rank = priority.get(hashtype)
        if rank is None:
            continue
        if rank in seen:
            raise JailbreakError('duplicate hash-ranked CodeDirectory: ' + label)
        seen.add(rank)
        digest = digests[hashtype](directory).digest()[:20].hex()
        if best is None or rank > best[0]:
            best = (rank, digest, hashtype)
    if best is None:
        raise JailbreakError('no CodeDirectory in signature: ' + label)
    return best[1], best[2]


def thin_arm64_macho(data, label):
    """Extract the arm64 (non-arm64e) slice from a FAT Mach-O, preserving its bytes/signature."""
    if len(data) < 8 or data[:4] != b'\xca\xfe\xba\xbe':
        return data
    nfat = struct.unpack_from('>I', data, 4)[0]
    if not (1 <= nfat <= 16) or 8 + nfat * 20 > len(data):
        raise JailbreakError('truncated FAT Mach-O: ' + label)
    for index in range(nfat):
        cpu, sub, offset, size, _align = struct.unpack_from('>IIIII', data, 8 + index * 20)
        if offset + size > len(data):
            raise JailbreakError('FAT Mach-O slice out of bounds: ' + label)
        if cpu == 0x0100000c and (sub & 0x00ffffff) == 0:
            return data[offset:offset + size]
    raise JailbreakError('FAT Mach-O lacks arm64 slice: ' + label)


def macho_cdhash(data, label):
    if len(data) < 4 or data[:4] not in (b'\xcf\xfa\xed\xfe', b'\xce\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
        return None
    if data[:4] == b'\xca\xfe\xba\xbe':
        data = thin_arm64_macho(data, label)
    if data[:4] != b'\xcf\xfa\xed\xfe':
        return None
    if len(data) < 32:
        raise JailbreakError('truncated Mach-O: ' + label)
    magic, cpu, subtype, filetype, ncmds, sizeofcmds, flags, reserved = \
        struct.unpack_from('<8I', data, 0)
    if cpu != 0x0100000c:
        return None
    if 32 + sizeofcmds > len(data):
        raise JailbreakError('truncated Mach-O load commands: ' + label)
    at = 32
    signature = None
    for _ in range(ncmds):
        if at + 8 > 32 + sizeofcmds:
            raise JailbreakError('truncated Mach-O command: ' + label)
        command, size = struct.unpack_from('<II', data, at)
        if size < 8 or size % 4 or at + size > 32 + sizeofcmds:
            raise JailbreakError('invalid Mach-O command size: ' + label)
        if command == 0x1d:
            if size < 16:
                raise JailbreakError('truncated code signature command: ' + label)
            dataoff, datasize = struct.unpack_from('<II', data, at + 8)
            if dataoff + datasize > len(data):
                raise JailbreakError('truncated code signature: ' + label)
            signature = data[dataoff:dataoff + datasize]
        at += size
    if at != 32 + sizeofcmds or signature is None:
        raise JailbreakError('missing or malformed Mach-O signature: ' + label)
    return signature_cdhash(signature, label)


def patch_macho_page(data, offset, replacement, label):
    """Replace bytes in a thin arm64 Mach-O and re-hash its ad-hoc page."""
    if len(data) < 32 or data[:4] != b'\xcf\xfa\xed\xfe':
        raise JailbreakError('not thin arm64 Mach-O: ' + label)
    if offset < 0 or offset + len(replacement) > len(data):
        raise JailbreakError('patch outside Mach-O: ' + label)
    ncmds, sizeofcmds = struct.unpack_from('<II', data, 16)
    if 32 + sizeofcmds > len(data):
        raise JailbreakError('truncated Mach-O load commands: ' + label)
    at = 32
    dataoff = datasize = None
    for _ in range(ncmds):
        if at + 8 > 32 + sizeofcmds:
            raise JailbreakError('truncated Mach-O command: ' + label)
        command, size = struct.unpack_from('<II', data, at)
        if size < 8 or size % 4 or at + size > 32 + sizeofcmds:
            raise JailbreakError('invalid Mach-O command: ' + label)
        if command == 0x1d:
            if size < 16:
                raise JailbreakError('truncated code signature command: ' + label)
            dataoff, datasize = struct.unpack_from('<II', data, at + 8)
        at += size
    if dataoff is None or dataoff + datasize > len(data):
        raise JailbreakError('missing Mach-O code signature: ' + label)
    out = bytearray(data)
    out[offset:offset + len(replacement)] = replacement
    sig = bytearray(data[dataoff:dataoff + datasize])
    smagic, slength, entries = struct.unpack_from('>III', sig, 0)
    if smagic != 0xfade0cc0 or slength > len(sig) or entries > 256:
        raise JailbreakError('unexpected Mach-O signature: ' + label)
    patched = 0
    for index in range(entries):
        slot, start = struct.unpack_from('>II', sig, 12 + index * 8)
        if slot > 4 or start + 44 > len(sig):
            continue
        cmagic, length = struct.unpack_from('>II', sig, start)
        if cmagic != 0xfade0c02 or start + length > len(sig):
            continue
        version, flags, hash_offset, ident_offset, n_special, n_code, \
            code_limit, hash_size, hash_type, platform, page_size, spare = \
            struct.unpack_from('>IIIIIIIBBBBI', sig, start + 8)
        if hash_type != 2 or hash_size != 32 or page_size != 12:
            raise JailbreakError('unexpected CodeDirectory hash scheme: ' + label)
        page = offset >> page_size
        if offset + len(replacement) > code_limit or page >= n_code:
            raise JailbreakError('patch outside signed code limit: ' + label)
        page_start = page << page_size
        page_end = min(page_start + (1 << page_size), code_limit)
        digest = hashlib.sha256(bytes(out[page_start:page_end])).digest()
        slot_at = start + hash_offset + page * hash_size
        if slot_at + hash_size > start + length:
            raise JailbreakError('CodeDirectory hash slot out of range: ' + label)
        sig[slot_at:slot_at + hash_size] = digest
        patched += 1
    if not patched:
        raise JailbreakError('no patchable CodeDirectory: ' + label)
    out[dataoff:dataoff + datasize] = sig
    return bytes(out)


def patch_trollstorelite(body, label):
    if sha256(body) != TROLLSTORE_MAIN_SHA256:
        raise JailbreakError('unexpected TrollStore Lite main binary: ' + label)
    if body[TROLLSTORE_PATCH_OFFSET:TROLLSTORE_PATCH_OFFSET + 4] != TROLLSTORE_PATCH_BEFORE:
        raise JailbreakError('unexpected TrollStore Lite call site: ' + label)
    return patch_macho_page(body, TROLLSTORE_PATCH_OFFSET,
                            TROLLSTORE_PATCH_AFTER, label)


def collect_bootstrap(data, entries, machos):
    if b'NGPUADD' in data[:8]:
        raise JailbreakError('bootstrap is not a tar')
    raw = subprocess.run(['zstd', '-dc'], input=data,
                         capture_output=True, check=True).stdout
    tar = tarfile.open(fileobj=io.BytesIO(raw), mode='r:')
    trimmed = 0
    for item in tar:
        name = item.name
        if name.startswith('./'):
            name = name[2:]
        name = name.rstrip('/')
        if name in ('.', 'var'):
            continue
        if not name.startswith('var/jb'):
            raise JailbreakError('unexpected bootstrap path: ' + item.name)
        relative = name[len('var/jb'):].lstrip('/')
        if relative == 'prep_bootstrap.sh' or relative in TRIM_FILES or any(
                relative.startswith(prefix) for prefix in TRIM_PREFIXES):
            trimmed += 1
            continue
        addon_name = 'jb' if not relative else 'jb/' + relative
        mode = item.mode & 0o7777
        if item.isdir():
            add_entry(entries, addon_name, TYPE_DIR, mode)
        elif item.issym():
            add_entry(entries, addon_name, TYPE_SYMLINK, 0o777,
                      item.linkname.encode())
        elif item.isfile():
            body = tar.extractfile(item).read()
            add_entry(entries, addon_name, TYPE_FILE, mode, body,
                      keep=relative == 'Library/dpkg/status')
            cd = macho_cdhash(body, addon_name)
            if cd:
                machos[addon_name] = cd
        elif item.islnk():
            raise JailbreakError('unsupported hardlink in bootstrap: ' + item.name)
        else:
            raise JailbreakError('unsupported bootstrap entry: ' + item.name)
    return trimmed


def parse_deb(data, label):
    control = None
    data_tar = None
    for name, member in ar_members(data):
        if name.startswith('control.tar'):
            tf = open_tar_member(name, member)
            for item in tf:
                if item.name.lstrip('./') == 'control' and item.isfile():
                    control = tf.extractfile(item).read().decode('utf-8')
        elif name.startswith('data.tar'):
            data_tar = open_tar_member(name, member)
    if control is None or data_tar is None:
        raise JailbreakError(f'{label}: missing control or data tar')
    fields = {}
    for line in control.splitlines():
        if ':' in line and not line.startswith(' '):
            key, value = line.split(':', 1)
            fields[key.strip()] = value.strip()
    return fields, control, data_tar


def append_status_package(entries, package_names, control):
    status_name = 'jb/Library/dpkg/status'
    if status_name not in entries:
        raise JailbreakError('bootstrap lacks dpkg status')
    prefixes = {'Package: ' + package + '\n' for package in package_names}
    stanzas = control.rstrip('\n') + '\n'
    old_text = entries[status_name]['data'].decode('utf-8', 'replace')
    blocks = [b for b in old_text.split('\n\n')
              if b.strip() and not any(b.startswith(p) for p in prefixes)]
    text = '\n\n'.join(blocks).rstrip('\n') + '\n\n' + stanzas
    entries[status_name]['data'] = text.encode()
    entries[status_name]['size'] = len(entries[status_name]['data'])
    entries[status_name]['packed'] = None


def add_virtual_packages(entries):
    stanzas = []
    for package, version, description in VIRTUAL_PACKAGES:
        stanzas.append(
            f'Package: {package}\n'
            'Essential: yes\n'
            'Status: install ok installed\n'
            'Priority: required\n'
            'Section: System\n'
            'Installed-Size: 0\n'
            'Architecture: all\n'
            f'Version: {version}\n'
            f'Description: {description}\n'
            'Maintainer: Procursus Team\n'
            'Tag: role::cydia\n')
        add_entry(entries, f'jb/Library/dpkg/info/{package}.list', TYPE_FILE,
                  0o644, b'.\n')
    append_status_package(entries, [name for name, _, _ in VIRTUAL_PACKAGES],
                          '\n\n'.join(stanzas))


def collect_deb_package(entries, machos, deb_path, expected, thin_arm64=False,
                        remap_prefixes=(), skip_prefixes=()):
    fields, control, data_tar = parse_deb(deb_path.read_bytes(), expected['label'])
    if (fields.get('Package'), fields.get('Version'), fields.get('Architecture')) != expected['control']:
        raise JailbreakError('unexpected %s control metadata: %r' % (
            expected['label'], fields))
    package = fields['Package']
    package_paths = ['/.']
    md5s = []
    for item in data_tar:
        name = item.name
        if name.startswith('./'):
            name = name[2:]
        name = name.rstrip('/')
        if name in ('', '.', 'var', 'var/jb'):
            continue
        if not name.startswith('var/jb/'):
            raise JailbreakError('unexpected %s archive entry: %s' % (
                expected['label'], item.name))
        relative = name[len('var/jb/'):]
        if any(relative == p.rstrip('/') or relative.startswith(p)
               for p in skip_prefixes):
            continue
        staged_relative = relative
        for src_prefix, dst_prefix in remap_prefixes:
            if staged_relative.startswith(src_prefix):
                staged_relative = dst_prefix + staged_relative[len(src_prefix):]
                break
        addon_name = 'jb/' + staged_relative
        mode = item.mode & 0o7777
        if item.isdir():
            if addon_name not in entries:
                add_entry(entries, addon_name, TYPE_DIR, mode)
            package_paths.append('/var/jb/' + relative)
        elif item.issym():
            add_entry(entries, addon_name, TYPE_SYMLINK, 0o777,
                      item.linkname.encode())
            package_paths.append('/var/jb/' + relative)
        elif item.isfile():
            body = data_tar.extractfile(item).read()
            if thin_arm64 and body[:4] == b'\xca\xfe\xba\xbe':
                body = thin_arm64_macho(body, addon_name)
            add_entry(entries, addon_name, TYPE_FILE, mode, body)
            cd = macho_cdhash(body, addon_name)
            if cd:
                machos[addon_name] = cd
            package_paths.append('/var/jb/' + relative)
            md5s.append(f'{hashlib.md5(body).hexdigest()}  var/jb/{relative}')
        else:
            raise JailbreakError('unsupported %s entry: %s' % (
                expected['label'], item.name))
    info_dir = 'jb/Library/dpkg/info'
    add_entry(entries, info_dir + '/' + package + '.list', TYPE_FILE, 0o644,
              ('\n'.join(package_paths) + '\n').encode())
    add_entry(entries, info_dir + '/' + package + '.md5sums', TYPE_FILE, 0o644,
              ('\n'.join(md5s) + '\n').encode())
    lines = control.rstrip('\n').split('\n')
    lines.insert(1, 'Status: install ok installed')
    append_status_package(entries, [package], '\n'.join(lines))
    return {'package': package, 'version': fields['Version'],
            'files': len(package_paths)}


def collect_sileo(entries, machos, deb_path):
    fields, control, data_tar = parse_deb(deb_path.read_bytes(), 'Sileo')
    if (fields.get('Package'), fields.get('Version'), fields.get('Architecture')) != (
            'org.coolstar.sileo', '2.5.1', 'iphoneos-arm64'):
        raise JailbreakError('unexpected Sileo control metadata: ' + repr(fields))
    package_paths = ['/.']
    md5s = []
    for item in data_tar:
        name = item.name
        if name.startswith('./'):
            name = name[2:]
        name = name.rstrip('/')
        if name in ('', '.', 'var', 'var/jb', 'var/jb/Applications'):
            continue
        if not name.startswith('var/jb/'):
            raise JailbreakError('unexpected Sileo archive entry: ' + item.name)
        relative = name[len('var/jb/'):]
        if relative != 'Applications/Sileo.app' and not relative.startswith('Applications/Sileo.app/'):
            raise JailbreakError('unexpected Sileo app path: ' + item.name)
        addon_name = 'jb/' + relative
        mode = item.mode & 0o7777
        if item.isdir():
            add_entry(entries, addon_name, TYPE_DIR, mode)
            package_paths.append('/var/jb/' + relative)
        elif item.issym():
            add_entry(entries, addon_name, TYPE_SYMLINK, 0o777,
                      item.linkname.encode())
            package_paths.append('/var/jb/' + relative)
        elif item.isfile():
            body = data_tar.extractfile(item).read()
            if relative == 'Applications/Sileo.app/giveMeRoot':
                mode = 0o4755
            add_entry(entries, addon_name, TYPE_FILE, mode, body)
            cd = macho_cdhash(body, addon_name)
            if cd:
                machos[addon_name] = cd
            package_paths.append('/var/jb/' + relative)
            md5s.append(f'{hashlib.md5(body).hexdigest()}  var/jb/{relative}')
        else:
            raise JailbreakError('unsupported Sileo entry: ' + item.name)
    # dpkg database registration (what dpkg -i would write for the unpacked app).
    info_dir = 'jb/Library/dpkg/info'
    add_entry(entries, info_dir, TYPE_DIR, 0o755)
    lines = control.rstrip('\n').split('\n')
    lines.insert(1, 'Status: install ok installed')
    lines.insert(2, 'Installed-Size: 1865')
    stanza = '\n'.join(lines) + '\n'
    status_name = 'jb/Library/dpkg/status'
    if status_name not in entries:
        raise JailbreakError('bootstrap lacks dpkg status')
    old_text = entries[status_name]['data'].decode('utf-8', 'replace')
    blocks = [b for b in old_text.split('\n\n')
              if b.strip() and not b.startswith('Package: org.coolstar.sileo\n')]
    text = '\n\n'.join(blocks).rstrip('\n') + '\n\n' + stanza
    entries[status_name]['data'] = text.encode()
    entries[status_name]['size'] = len(entries[status_name]['data'])
    entries[status_name]['packed'] = None
    add_entry(entries, info_dir + '/org.coolstar.sileo.list', TYPE_FILE, 0o644,
              ('\n'.join(package_paths) + '\n').encode())
    add_entry(entries, info_dir + '/org.coolstar.sileo.md5sums', TYPE_FILE, 0o644,
              ('\n'.join(md5s) + '\n').encode())
    # Copy control maintainer scripts as dpkg would.
    for name, member in ar_members(deb_path.read_bytes()):
        if not name.startswith('control.tar'):
            continue
        tf = open_tar_member(name, member)
        for item in tf:
            base = item.name.rsplit('/', 1)[-1]
            if item.isfile() and base in ('postinst', 'prerm', 'postrm', 'preinst', 'triggers', 'conffiles'):
                body = tf.extractfile(item).read()
                mode = 0o755 if base.endswith(('inst', 'rm')) else 0o644
                add_entry(entries, f'{info_dir}/org.coolstar.sileo.{base}', TYPE_FILE, mode, body)
    return {'package': 'org.coolstar.sileo', 'version': '2.5.1', 'files': len(package_paths)}


def collect_trollstorelite(entries, machos, deb_path):
    fields, control, data_tar = parse_deb(deb_path.read_bytes(), 'TrollStore Lite')
    if (fields.get('Package'), fields.get('Version'), fields.get('Architecture')) != (
            'com.opa334.trollstorelite', '2.1.1', 'iphoneos-arm64'):
        raise JailbreakError('unexpected TrollStore Lite control metadata: ' + repr(fields))
    patched = {}
    for item in data_tar:
        name = item.name
        if name.startswith('./'):
            name = name[2:]
        name = name.rstrip('/')
        if name in ('', '.', 'var', 'var/jb', 'var/jb/Applications'):
            continue
        if not name.startswith('var/jb/'):
            raise JailbreakError('unexpected TrollStore Lite entry: ' + item.name)
        relative = name[len('var/jb/'):]
        if relative != 'Applications/TrollStoreLite.app' and not relative.startswith('Applications/TrollStoreLite.app/'):
            raise JailbreakError('unexpected TrollStore Lite app path: ' + item.name)
        addon_name = 'jb/' + relative
        mode = item.mode & 0o7777
        if item.isdir():
            add_entry(entries, addon_name, TYPE_DIR, mode)
        elif item.issym():
            add_entry(entries, addon_name, TYPE_SYMLINK, 0o777,
                      item.linkname.encode())
        elif item.isfile():
            body = data_tar.extractfile(item).read()
            if relative == TROLLSTORE_MAIN:
                before = macho_cdhash(body, addon_name)
                body = patch_trollstorelite(body, addon_name)
                after = macho_cdhash(body, addon_name)
                patched = {'file': addon_name,
                           'offset': hex(TROLLSTORE_PATCH_OFFSET),
                           'cdhash_before': before[0] if before else None,
                           'cdhash_after': after[0] if after else None}
            add_entry(entries, addon_name, TYPE_FILE, mode, body)
            cd = macho_cdhash(body, addon_name)
            if cd:
                machos[addon_name] = cd
        else:
            raise JailbreakError('unsupported TrollStore Lite entry: ' + item.name)
    if not patched:
        raise JailbreakError('TrollStore Lite main binary missing from archive')
    return {'package': 'com.opa334.trollstorelite', 'version': '2.1.1',
            'patched': patched}


def mirror_staged_apps(entries):
    """Also place Sileo/TrollStoreLite under Data staged_system_apps for /Applications."""
    for name in sorted(list(entries)):
        if not name.startswith('jb/Applications/'):
            continue
        rest = name[len('jb/Applications/'):]
        if rest not in ('Sileo.app', 'TrollStoreLite.app') and not rest.startswith(('Sileo.app/', 'TrollStoreLite.app/')):
            continue
        entry = entries[name]
        target = 'staged/' + rest
        if entry['type'] == TYPE_DIR:
            add_entry(entries, target, TYPE_DIR, entry['mode'])
        elif entry['type'] == TYPE_SYMLINK:
            add_entry(entries, target, TYPE_SYMLINK, entry['mode'], entry['data'])
        else:
            add_entry(entries, target, TYPE_FILE, entry['mode'],
                      packed=entry['packed'], size=entry['size'])


def link_jb_apps(entries, machos):
    """Keep real staged copies for /Applications and symlink /var/jb paths."""
    for app in ('Sileo.app', 'TrollStoreLite.app'):
        if 'staged/' + app not in entries:
            raise JailbreakError('missing staged app: ' + app)
        prefix = 'jb/Applications/' + app
        removed = [name for name in entries
                   if name == prefix or name.startswith(prefix + '/')]
        if not removed:
            raise JailbreakError('missing jb app: ' + app)
        for name in removed:
            del entries[name]
        add_entry(entries, prefix, TYPE_SYMLINK, 0o777,
                  b'/Applications/' + app.encode())
    for old in [name for name in machos if name.startswith('jb/Applications/')]:
        machos['staged/' + old[len('jb/Applications/'):]] = machos.pop(old)


def collect_extra_addon(entries, machos, path):
    data = Path(path).read_bytes()
    count, reserved, total = struct.unpack_from('<IIQ', data, 8)
    if reserved:
        raise JailbreakError('bad NGPUADD2 header: ' + str(path))
    if data[:8] != b'NGPUADD2' or total != len(data) or not count or count > 4096:
        raise JailbreakError('bad NGPUADD2 extra addon: ' + str(path))
    at = 24
    for _ in range(count):
        if at + 24 > len(data):
            raise JailbreakError('truncated NGPUADD2 entry: ' + str(path))
        name_len, mode, size, packed = struct.unpack_from('<IIQQ', data, at)
        at += 24
        name_padded = (name_len + 7) & ~7
        if not (2 <= name_len <= 160) or at + name_padded > len(data):
            raise JailbreakError('bad NGPUADD2 name: ' + str(path))
        raw_name = data[at:at + name_len]
        if raw_name[-1] != 0:
            raise JailbreakError('unterminated NGPUADD2 name: ' + str(path))
        name = raw_name[:-1].decode()
        at += name_padded
        if packed == 0 or packed > 0x7fffffff or at + ((packed + 7) & ~7) > len(data):
            raise JailbreakError('bad NGPUADD2 data: ' + str(path))
        if mode & ~0o777:
            raise JailbreakError('bad NGPUADD2 mode: ' + str(path))
        packed_data = data[at:at + packed]
        at += (packed + 7) & ~7
        add_entry(entries, name, TYPE_FILE, mode, size=size,
                  packed=packed_data)
        body = zlib.decompress(packed_data)
        if len(body) != size:
            raise JailbreakError('NGPUADD2 size mismatch: ' + name)
        if name in ('xpc/launchd.plist', 'xpc/launchd.plist.sig'):
            entries[name]['data'] = body
        cd = macho_cdhash(body, name)
        if cd:
            machos[name] = cd
        elif name.endswith('.sig'):
            cd = signature_cdhash(body, name)
            if cd:
                machos[name[:-4]] = cd
    if at != len(data):
        raise JailbreakError('NGPUADD2 trailing data: ' + str(path))


PWD_MKDB_JOB_KEY = '/System/Library/LaunchDaemons/org.unixnu.gta4l-pwd-mkdb.plist'
PWD_MKDB_JOB = {
    'Label': 'org.unixnu.gta4l-pwd-mkdb',
    'ProgramArguments': [
        '/var/jb/usr/sbin/pwd_mkdb', '-p', '/var/jb/etc/master.passwd'
    ],
    'RunAtLoad': True,
    'UserName': 'root',
    'Umask': 0o022,
    'ProcessType': 'Background',
    'ThrottleInterval': 0,
}
ELLEKIT_LOADER_JOB_KEY = '/System/Library/LaunchDaemons/org.unixnu.gta4l-ellekit-loader.plist'
ELLEKIT_LOADER_JOB = {
    'Label': 'org.unixnu.gta4l-ellekit-loader',
    'ProgramArguments': [
        '/var/jb/usr/bin/dash', '-c',
        '/var/jb/usr/libexec/ellekit/loader && /var/jb/usr/bin/sbreload',
    ],
    'RunAtLoad': True,
    'UserName': 'root',
    'ProcessType': 'Background',
    'ThrottleInterval': 0,
}


def sign_launchd_plist(plist, template):
    """Recompute the SHA-256 CodeDirectory of a detached launchd cache signature."""
    smagic, slength, count = struct.unpack_from('>III', template, 0)
    if smagic != 0xfade0cc0 or slength != len(template) or not 1 <= count <= 16:
        raise JailbreakError('unexpected launchd cache signature')
    blobs = []
    signed = False
    for index in range(count):
        slot, offset = struct.unpack_from('>II', template, 12 + index * 8)
        if offset + 8 > len(template):
            raise JailbreakError('truncated launchd cache signature index')
        magic, length = struct.unpack_from('>II', template, offset)
        if offset + length > len(template):
            raise JailbreakError('truncated launchd cache signature blob')
        blob = template[offset:offset + length]
        if slot == 0:
            if magic != 0xfade0c02 or length < 44:
                raise JailbreakError('launchd cache signature lacks a CodeDirectory')
            hash_offset = struct.unpack_from('>I', blob, 16)[0]
            hash_size = blob[36]
            hash_type = blob[37]
            page_size = 1 << blob[39]
            if hash_type != 2 or hash_size != 32 or hash_offset > length:
                raise JailbreakError('unsupported launchd cache CodeDirectory')
            pages = (len(plist) + page_size - 1) // page_size
            code = bytearray(blob[:hash_offset])
            for page in range(pages):
                code += hashlib.sha256(plist[page * page_size:(page + 1) * page_size]).digest()
            struct.pack_into('>I', code, 4, len(code))
            struct.pack_into('>I', code, 28, pages)
            struct.pack_into('>I', code, 32, len(plist))
            blob = bytes(code)
            signed = True
        blobs.append((slot, blob))
    if not signed:
        raise JailbreakError('launchd cache signature lacks a CodeDirectory')
    total = 12 + 8 * len(blobs) + sum(len(blob) for _, blob in blobs)
    out = bytearray(struct.pack('>III', 0xfade0cc0, total, len(blobs)))
    offset = 12 + 8 * len(blobs)
    for slot, blob in blobs:
        out += struct.pack('>II', slot, offset)
        offset += len(blob)
    for _, blob in blobs:
        out += blob
    return bytes(out)


def add_launchd_job(entries, machos, job_key, job_spec, label):
    """Add a LaunchDaemon job to the owner launchd cache and re-sign its signature."""
    plist_entry = entries.get('xpc/launchd.plist')
    sig_entry = entries.get('xpc/launchd.plist.sig')
    if plist_entry is None or sig_entry is None or not plist_entry['data'] or not sig_entry['data']:
        return
    cache = plistlib.loads(plist_entry['data'])
    jobs = cache.get('LaunchDaemons')
    if not isinstance(jobs, dict):
        raise JailbreakError('launchd cache lacks LaunchDaemons')
    if jobs.get(job_key) == job_spec:
        return
    if job_key in jobs:
        raise JailbreakError(f'launchd cache already owns {label} job')
    jobs[job_key] = dict(job_spec)
    plist = plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False)
    signature = sign_launchd_plist(plist, sig_entry['data'])
    for name, body in (('xpc/launchd.plist', plist), ('xpc/launchd.plist.sig', signature)):
        entry = entries[name]
        entry['size'] = len(body)
        entry['packed'] = zlib.compress(body, 9)
        entry['data'] = body
    machos['xpc/launchd.plist'] = signature_cdhash(signature, 'xpc/launchd.plist.sig')


def add_pwd_mkdb_job(entries, machos):
    """Add the one-shot pwd_mkdb LaunchDaemon to the owner launchd cache."""
    add_launchd_job(entries, machos, PWD_MKDB_JOB_KEY, PWD_MKDB_JOB, 'pwd_mkdb')


def add_ellekit_loader_job(entries, machos):
    """Add the boot-time ElleKit loader LaunchDaemon to the owner launchd cache."""
    add_launchd_job(entries, machos, ELLEKIT_LOADER_JOB_KEY, ELLEKIT_LOADER_JOB, 'ellekit-loader')


def parse_trust(data):
    if len(data) < 4:
        raise JailbreakError('truncated trust bundle')
    count = struct.unpack_from('<I', data)[0]
    if not (1 <= count <= 128) or 4 + 4 * count > len(data):
        raise JailbreakError('bad trust module count')
    starts = list(struct.unpack_from(f'<{count}I', data, 4))
    if starts != sorted(starts) or starts[0] < 4 + 4 * count:
        raise JailbreakError('bad trust offsets')
    ends = starts[1:] + [len(data)]
    modules = []
    hashes = {}
    for start, end in zip(starts, ends):
        if end <= start:
            raise JailbreakError('empty trust module')
        module = data[start:end]
        version, ident, entries = struct.unpack_from('<I16sI', module, 0)
        if version != 2 or len(module) != 24 + entries * 24 or not entries:
            raise JailbreakError('trust module is not version 2')
        entries_list = []
        for index in range(entries):
            raw = module[24 + index * 24:48 + index * 24]
            if raw[20] not in (1, 2, 3, 4):
                raise JailbreakError('bad trust entry')
            key = raw[:20]
            if key in hashes and hashes[key] != raw[20]:
                raise JailbreakError('trust hash type conflict')
            hashes[key] = raw[20]
            entries_list.append(raw[:20])
        if entries_list != sorted(entries_list) or len(set(entries_list)) != len(entries_list):
            raise JailbreakError('trust module entries not sorted')
        modules.append(module)
    return modules, hashes


def build_trust(base, machos):
    if sha256(base) != BASE_TRUST_SHA256:
        raise JailbreakError('original 22H390 trust bundle SHA-256 mismatch')
    modules, existing = parse_trust(base)
    additions = {}
    for name, (cdhash, hash_type) in sorted(machos.items()):
        raw = bytes.fromhex(cdhash)
        if len(raw) != 20:
            raise JailbreakError('bad CDHash for ' + name)
        if raw in existing and existing[raw] != hash_type:
            raise JailbreakError('CDHash type conflict for ' + name)
        additions[raw] = hash_type
    new_hashes = {h: t for h, t in additions.items() if h not in existing}
    if new_hashes:
        ident = uuid.uuid5(
            uuid.NAMESPACE_URL,
            'org.unixnu.gta4l-jb-18:' + ''.join(
                h.hex() + str(new_hashes[h]) for h in sorted(new_hashes))).bytes
        module = struct.pack('<I16sI', 2, ident, len(new_hashes)) + b''.join(
            h + bytes([new_hashes[h], 0, 0, 0]) for h in sorted(new_hashes))
        modules.append(module)
    cursor = 4 + 4 * len(modules)
    offsets = []
    for module in modules:
        offsets.append(cursor)
        cursor += len(module)
    bundle = struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)
    parse_trust(bundle)
    return bundle, [{'cdhash': h.hex(), 'hash_type': t} for h, t in sorted(new_hashes.items())]


def build_addon(entries):
    ordered = sorted(entries.values(), key=lambda e: (0 if e['type'] == TYPE_DIR else 1, e['name']))
    if len(ordered) > MAX_ENTRIES:
        raise JailbreakError('too many addon entries: %d > %d' % (len(ordered), MAX_ENTRIES))
    body = b''
    for entry in ordered:
        name = entry['name'].encode() + b'\0'
        if len(name) > MAX_NAME + 1:
            raise JailbreakError('addon path too long: ' + entry['name'])
        if entry['type'] == TYPE_FILE:
            packed = entry['packed']
            if packed is None:
                packed = zlib.compress(entry['data'], 9)
            size, payload = entry['size'], packed
        elif entry['type'] == TYPE_SYMLINK:
            size = entry['size']
            payload = entry['data']
        else:
            size, payload = 0, b''
        if size > 0x7fffffff or len(payload) > 0x7fffffff:
            raise JailbreakError('entry too large: ' + entry['name'])
        body += struct.pack('<IIIIIIQQ', len(name), entry['mode'], entry['type'],
                            entry['uid'], entry['gid'], 0, size, len(payload))
        body += pad8(name) + pad8(payload)
    total = 24 + len(body)
    if total > MAX_ADDON_BYTES:
        raise JailbreakError('addon too large: %d > %d' % (total, MAX_ADDON_BYTES))
    return b'NGPUADD3' + struct.pack('<IIQ', len(ordered), 0, total) + body


def parse_addon_v3(data):
    if len(data) < 24 or data[:8] != b'NGPUADD3':
        raise JailbreakError('not NGPUADD3')
    count, reserved, total = struct.unpack_from('<IIQ', data, 8)
    if reserved or total != len(data) or count > MAX_ENTRIES:
        raise JailbreakError('bad NGPUADD3 header')
    entries = []
    at = 24
    for _ in range(count):
        if at + 40 > len(data):
            raise JailbreakError('truncated NGPUADD3 entry')
        name_len, mode, kind, uid, gid, res, size, packed = \
            struct.unpack_from('<IIIIIIQQ', data, at)
        at += 40
        if res or mode & ~0o7777 or kind not in (TYPE_FILE, TYPE_DIR, TYPE_SYMLINK):
            raise JailbreakError('bad NGPUADD3 entry header')
        name_padded = (name_len + 7) & ~7
        data_padded = (packed + 7) & ~7
        if not (2 <= name_len <= MAX_NAME + 1) or at + name_padded + data_padded > len(data):
            raise JailbreakError('bad NGPUADD3 entry bounds')
        raw_name = data[at:at + name_len]
        if raw_name[-1] != 0:
            raise JailbreakError('unterminated NGPUADD3 name')
        name = raw_name[:-1].decode()
        at += name_padded
        payload = data[at:at + packed]
        at += data_padded
        if kind == TYPE_DIR:
            if size or packed:
                raise JailbreakError('dir with data')
        elif kind == TYPE_SYMLINK:
            if size != packed or len(payload) != size:
                raise JailbreakError('bad symlink payload')
        else:
            if len(zlib.decompress(payload)) != size:
                raise JailbreakError('bad file payload')
        entries.append({'name': name, 'mode': mode, 'type': kind, 'uid': uid, 'gid': gid,
                        'size': size, 'packed': packed})
    if at != len(data):
        raise JailbreakError('NGPUADD3 trailing data')
    return entries


def build(args):
    fetch = bool(getattr(args, 'fetch', False))
    bootstrap = verify_input('bootstrap', args.bootstrap, fetch=fetch)
    sileo = verify_input('sileo', args.sileo_deb, fetch=fetch)
    troll = verify_input('trollstorelite', args.trollstorelite_deb, fetch=fetch)
    ldid = verify_input('ldid', args.ldid, fetch=fetch)
    verify_input('libkrw0_tfp0', args.libkrw0_tfp0_deb, fetch=fetch)
    verify_input('ellekit', args.ellekit_deb, fetch=fetch)
    verify_input('preferenceloader', args.preferenceloader_deb, fetch=fetch)
    entries = {}
    machos = {}
    add_entry(entries, 'jb', TYPE_DIR, 0o755)
    trimmed = collect_bootstrap(bootstrap, entries, machos)
    add_virtual_packages(entries)
    krw_info = collect_deb_package(entries, machos, args.libkrw0_tfp0_deb, {
        'label': 'libkrw0-tfp0',
        'control': ('libkrw0-tfp0', '1.1.1-2', 'iphoneos-arm64'),
    })
    ellekit_info = collect_deb_package(entries, machos, args.ellekit_deb, {
        'label': 'ElleKit',
        'control': ('ellekit', '1.2', 'iphoneos-arm64'),
    }, thin_arm64=True)
    # iPadOS 18's Swift Settings rewrite removed PSUIPrefsListController and
    # PrefsListController; stage Dhinak G's PreferenceLoader 2.2.8 (which hooks
    # PSGGeneralController in Settings -> General and mutably copies _specifiers).
    if 'jb/usr/lib/TweakInject' not in entries:
        add_entry(entries, 'jb/usr/lib/TweakInject', TYPE_DIR, 0o755)
    pl_info = collect_deb_package(
        entries, machos, args.preferenceloader_deb, {
            'label': 'PreferenceLoader',
            'control': ('preferenceloader', '2.2.8', 'iphoneos-arm64'),
        },
        thin_arm64=True,
        remap_prefixes=(('Library/MobileSubstrate/DynamicLibraries/', 'usr/lib/TweakInject/'),),
        skip_prefixes=('usr/include/',),
    )
    # Tweak maintainer scripts (e.g. SnowBoard postinst) use #!/bin/bash; keep
    # bash trimmed for the 80 MiB payload budget and alias it to dash.
    if 'jb/bin/bash' not in entries:
        add_entry(entries, 'jb/bin/bash', TYPE_SYMLINK, 0o777, b'/var/jb/usr/bin/dash')
    if 'jb/usr/bin/bash' not in entries:
        add_entry(entries, 'jb/usr/bin/bash', TYPE_SYMLINK, 0o777, b'/var/jb/usr/bin/dash')
    # Sileo identifies the Procursus rootless bootstrap through a jailbreak marker; without it it
    # falls back to rootful paths (/bin/mkdir etc., absent on iOS 18) and cannot create sileolists.
    add_entry(entries, 'jb/.installed_dopamine', TYPE_FILE, 0o644, b'')
    # The rootless bootstrap owns /var/jb/var/mobile; keep mobile's ownership and
    # ensure mobile owns its rootless Library/Preferences directory for tweak prefs.
    if 'jb/var/mobile' in entries:
        entries['jb/var/mobile']['uid'] = 501
        entries['jb/var/mobile']['gid'] = 501
    for mobile_dir in ('jb/var/mobile/Library', 'jb/var/mobile/Library/Preferences'):
        if mobile_dir not in entries:
            add_entry(entries, mobile_dir, TYPE_DIR, 0o755, uid=501, gid=501)
    sileo_info = collect_sileo(entries, machos, args.sileo_deb)
    troll_info = collect_trollstorelite(entries, machos, args.trollstorelite_deb)
    mirror_staged_apps(entries)
    link_jb_apps(entries, machos)
    if 'patched' in troll_info:
        troll_info['patched']['file'] = 'staged/TrollStoreLite.app/TrollStoreLite'
    add_entry(entries, 'jb/usr/bin/ldid', TYPE_FILE, 0o755, ldid)
    cd = macho_cdhash(ldid, 'jb/usr/bin/ldid')
    if cd:
        machos['jb/usr/bin/ldid'] = cd
    extras = []
    for path in args.extra_addon or []:
        collect_extra_addon(entries, machos, Path(path))
        extras.append(str(path))
    add_pwd_mkdb_job(entries, machos)
    add_ellekit_loader_job(entries, machos)
    addon = build_addon(entries)
    parsed = parse_addon_v3(addon)
    if len(parsed) != len(entries):
        raise JailbreakError('NGPUADD3 round-trip count mismatch')
    trust, new_hashes = build_trust(args.base_trust.read_bytes(), machos)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    addon_path = args.output_dir / 'jb.addon'
    trust_path = args.output_dir / 'jb-trust.bundle'
    addon_path.write_bytes(addon)
    trust_path.write_bytes(trust)
    by_type = {t: sum(1 for e in entries.values() if e['type'] == t)
               for t in (TYPE_FILE, TYPE_DIR, TYPE_SYMLINK)}
    report = {
        'pins': {name: pin['sha256'] for name, pin in PINS.items()},
        'base_trust_sha256': BASE_TRUST_SHA256,
        'addon': {'path': str(addon_path.relative_to(ROOT)) if addon_path.is_relative_to(ROOT) else str(addon_path),
                  'sha256': sha256(addon), 'bytes': len(addon), 'entries': len(entries)},
        'types': {'file': by_type[TYPE_FILE], 'dir': by_type[TYPE_DIR], 'symlink': by_type[TYPE_SYMLINK]},
        'trimmed_prefixes': list(TRIM_PREFIXES),
        'trimmed_entries': trimmed,
        'sileo': sileo_info,
        'trollstorelite': troll_info,
        'libkrw0_tfp0': krw_info,
        'ellekit': ellekit_info,
        'preferenceloader': pl_info,
        'virtual_packages': [name for name, _, _ in VIRTUAL_PACKAGES],
        'extra_addons': extras,
        'machos': len(machos),
        'added_cdhashes': new_hashes,
        'trust_bundle': {'path': str(trust_path.relative_to(ROOT)) if trust_path.is_relative_to(ROOT) else str(trust_path),
                         'sha256': sha256(trust), 'bytes': len(trust)},
    }
    (args.output_dir / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({k: report[k] for k in ('addon', 'types', 'machos', 'trust_bundle')}, indent=2))
    return report


def self_test():
    entries = {}
    add_entry(entries, 'jb', TYPE_DIR, 0o755)
    add_entry(entries, 'jb/usr', TYPE_DIR, 0o755)
    add_entry(entries, 'jb/usr/bin', TYPE_DIR, 0o755)
    add_entry(entries, 'jb/usr/bin/hello', TYPE_FILE, 0o755, b'hello')
    add_entry(entries, 'jb/usr/bin/su', TYPE_FILE, 0o4755, b'su')
    add_entry(entries, 'jb/usr/bin/sh', TYPE_SYMLINK, 0o777, b'/var/jb/usr/bin/dash')
    add_entry(entries, 'addons/test.txt', TYPE_FILE, 0o644, b'extra')
    addon = build_addon(entries)
    parsed = parse_addon_v3(addon)
    assert len(parsed) == len(entries)
    assert any(p['type'] == TYPE_SYMLINK and p['name'] == 'jb/usr/bin/sh' for p in parsed)
    assert any(p['mode'] == 0o4755 and p['name'] == 'jb/usr/bin/su' for p in parsed)
    # Virtual packages from prep_bootstrap's firmware helper must land in dpkg status.
    status_entries = {}
    add_entry(status_entries, 'jb', TYPE_DIR, 0o755)
    add_entry(status_entries, 'jb/Library', TYPE_DIR, 0o755)
    add_entry(status_entries, 'jb/Library/dpkg', TYPE_DIR, 0o755)
    add_entry(status_entries, 'jb/Library/dpkg/info', TYPE_DIR, 0o755)
    add_entry(status_entries, 'jb/Library/dpkg/status', TYPE_FILE, 0o644,
              b'Package: dummy\nVersion: 1\nStatus: install ok installed\n', keep=True)
    add_virtual_packages(status_entries)
    status = status_entries['jb/Library/dpkg/status']['data'].decode()
    assert 'Package: firmware\n' in status and 'Version: 18.7.12\n' in status
    assert 'Package: cy+cpu.arm64\n' in status and 'Package: dummy\n' in status
    # Synthetic ad-hoc signed Mach-O: the page patch must update the
    # CodeDirectory page hash so macho_cdhash returns a new digest.
    page = bytearray(4096)
    page[:32] = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 2, 1, 16, 0, 0)
    cd_len = 44 + 32
    sig_len = 20 + cd_len
    page[32:48] = struct.pack('<IIII', 0x1d, 16, 4096, sig_len)
    cd_header = struct.pack('>IIIIIIIIIBBBBI', 0xfade0c02, cd_len, 0x20400,
                            0, 44, 44, 0, 1, 4096, 32, 2, 0, 12, 0)
    sig = struct.pack('>III', 0xfade0cc0, sig_len, 1) + \
        struct.pack('>II', 0, 20) + cd_header + hashlib.sha256(page).digest()
    synthetic = bytes(page) + sig
    before = macho_cdhash(synthetic, 'self-test')
    patched = patch_macho_page(synthetic, 0x100, b'\x1f\x20\x03\xd5', 'self-test')
    after = macho_cdhash(patched, 'self-test')
    assert before and after and before != after
    assert patched[0x100:0x104] == b'\x1f\x20\x03\xd5'
    assert hashlib.sha256(patched[:4096]).digest() in patched[4096:]
    # Synthetic FAT Mach-O (arm64 + arm64e): thin_arm64_macho must extract the
    # arm64 slice verbatim and macho_cdhash must match the thin arm64 CDHash.
    fat_header = struct.pack('>II', 0xcafebabe, 2)
    slice0_off = 4096
    slice1_off = slice0_off + ((len(synthetic) + 4095) & ~4095)
    fat = (fat_header +
           struct.pack('>IIIII', 0x0100000c, 0, slice0_off, len(synthetic), 12) +
           struct.pack('>IIIII', 0x0100000c, 0x80000002, slice1_off, len(synthetic), 12))
    fat = fat.ljust(slice0_off, b'\0') + synthetic
    fat = fat.ljust(slice1_off, b'\0') + patched
    assert thin_arm64_macho(fat, 'fat-self-test') == synthetic
    assert macho_cdhash(fat, 'fat-self-test') == before
    # Synthetic launchd cache: both pwd_mkdb and ellekit-loader jobs must be
    # merged and re-signed cleanly.
    lc_plist = plistlib.dumps({'LaunchDaemons': {}}, fmt=plistlib.FMT_BINARY)
    lc_pages = (len(lc_plist) + 4095) // 4096
    lc_cd_len = 44 + 32 * lc_pages
    lc_sig_len = 20 + lc_cd_len
    lc_cd = struct.pack('>IIIIIIIIIBBBBI', 0xfade0c02, lc_cd_len, 0x20400,
                        0, 44, 44, 0, lc_pages, len(lc_plist), 32, 2, 0, 12, 0)
    lc_cd += b''.join(hashlib.sha256(lc_plist[i * 4096:(i + 1) * 4096]).digest()
                      for i in range(lc_pages))
    lc_sig = struct.pack('>III', 0xfade0cc0, lc_sig_len, 1) + struct.pack('>II', 0, 20) + lc_cd
    lc_entries = {}
    lc_machos = {}
    add_entry(lc_entries, 'xpc/launchd.plist', TYPE_FILE, 0o644, lc_plist, keep=True)
    add_entry(lc_entries, 'xpc/launchd.plist.sig', TYPE_FILE, 0o644, lc_sig, keep=True)
    add_pwd_mkdb_job(lc_entries, lc_machos)
    add_ellekit_loader_job(lc_entries, lc_machos)
    merged_lc = plistlib.loads(lc_entries['xpc/launchd.plist']['data'])
    assert merged_lc['LaunchDaemons'].get(PWD_MKDB_JOB_KEY) == PWD_MKDB_JOB
    assert merged_lc['LaunchDaemons'].get(ELLEKIT_LOADER_JOB_KEY) == ELLEKIT_LOADER_JOB
    assert 'xpc/launchd.plist' in lc_machos
    # Synthetic trust merge accepts only the pinned original; just test parse_trust on it.
    trust = ROOT / 'out/gta4l/original-static-system-trust-22H390/original-static-system.bundle'
    if trust.is_file():
        modules, hashes = parse_trust(trust.read_bytes())
        assert modules and hashes
    print('PASS gta4l jailbreak builder self-test')


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--bootstrap', type=Path, default=INPUTS / PINS['bootstrap']['file'])
    parser.add_argument('--sileo-deb', type=Path, default=ROOT / 'out/gta4l/apps-18/inputs' / PINS['sileo']['file'])
    parser.add_argument('--trollstorelite-deb', type=Path, default=INPUTS / PINS['trollstorelite']['file'])
    parser.add_argument('--libkrw0-tfp0-deb', type=Path, default=INPUTS / PINS['libkrw0_tfp0']['file'])
    parser.add_argument('--ellekit-deb', type=Path, default=INPUTS / PINS['ellekit']['file'])
    parser.add_argument('--preferenceloader-deb', type=Path, default=INPUTS / PINS['preferenceloader']['file'])
    parser.add_argument('--ldid', type=Path, default=INPUTS / PINS['ldid']['file'])
    parser.add_argument('--base-trust', type=Path,
                        default=ROOT / 'out/gta4l/original-static-system-trust-22H390/original-static-system.bundle')
    parser.add_argument('--extra-addon', action='append', type=Path, default=[],
                        help='NGPUADD2 addon to merge (repeatable: GPU, Wi-Fi supplicant)')
    parser.add_argument('--output-dir', type=Path, default=ROOT / 'out/gta4l/jb-18')
    parser.add_argument('--fetch', action='store_true',
                        help='download missing pinned public inputs before building')
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    try:
        build(args)
    except (JailbreakError, OSError, tarfile.TarError, ValueError, KeyError) as error:
        raise SystemExit('build-gta4l-jailbreak: ' + str(error))


if __name__ == '__main__':
    main()
