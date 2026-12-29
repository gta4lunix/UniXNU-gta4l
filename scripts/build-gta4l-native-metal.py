#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build NativeAdrenoMetal.bundle (UniXNU/NativeMetal) for gta4l: iPadOS 18.7.12 (22H390), arm64, Adreno 610.

usage: build-gta4l-native-metal.py OUT_DIR [--remote SSH_DESTINATION] [--keep-remote]

The same steps as UniXNU scripts/build-native-metal-plugin.py build_bundle (upstream 484b8a6), for an
arm64-apple-ios18.0 target, which upstream does not have (it builds arm64e macos27/ios27). The 22H390
userland is arm64 and the SM6115 cores have no pointer authentication, so the Rust PAC boundary,
symbol renames and post-link rewrite are not used. The rest is unchanged:
  1. Mesa 85fda3b with the seven compiler patches in patches/components/mesa (the set the host
     build in .cache/gpu-native/mesa-work carries), configured compiler-only for the target, and
     its fourteen compiler archives (ir3, isa, nir, vtn, util...); no Vulkan or Gallium driver.
  2. NativeMetal at its pin with patches/components/NativeMetal/gta4l-a610-gen6.patch: the Rust
     staticlib native-metal-v2-ffi for aarch64-apple-ios, cpp/pm4-a740, cpp/compiler-shim and
     cpp/air-to-nir, and the Objective-C++ frontend objc/NativeAdrenoMetalV2.
  3. One MH_BUNDLE (Foundation, Metal, IOSurface, IOKit, QuartzCore), stripped, Info.plist with
     NSPrincipalClass NativeAdrenoMetalDevice and MinimumOSVersion 18.0, ad-hoc signed with 4 KiB
     pages, plus gpu-build.json and bundle-receipt.json (CDHash, hashes, pins).

Everything compiles on macOS with Xcode's iPhoneOS SDK and rustup's aarch64-apple-ios target: locally,
or on the --remote host over ssh (an argument only; never recorded). The local inputs are the pinned,
patched checkouts under the device's .cache/gpu-native (NativeMetal and mesa-work); this script resets
NativeMetal to its pin and reapplies the recorded patch first.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / '.cache/gpu-native'
PATCHES = ROOT / 'patches/components'
NATIVE_METAL = ('https://github.com/UniXNU/NativeMetal.git', '7b8620cbd28a257d87d67d1ce3298dd4ad7f8911',
                'NativeMetal/gta4l-a610-gen6.patch')
MESA_COMMIT = '85fda3b36405bcaea8bffc64aa4f2651dc90770d'
MESA_PATCHES = ('freedreno-tools-nir', 'ir3-darwin-build-id', 'ir3-portable-asm-roundtrip',
                'ir3-fragment-consts-leave-pipeline-space', 'ir3-fuse-subgroup-reduce-clusters',
                'ir3-opt-hoist-simplify-imul', 'ir3-dedup-preamble-slots')
TRIPLE = 'arm64-apple-ios18.0'
# UniXNU scripts/data/adreno-compiler-inputs.json "bison".
BISON = ('https://ftp.gnu.org/gnu/bison/bison-3.8.2.tar.xz',
         '9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2')
RUST_TRIPLE = 'aarch64-apple-ios'
# DEVELOPER_DIR overrides it on hosts whose Xcode lives elsewhere (GitHub macOS runners).
DEVELOPER = os.environ.get('DEVELOPER_DIR') or '/Applications/Xcode.app/Contents/Developer'
IDENTIFIER = 'org.blu-sharky.NativeAdrenoMetal'
# Only Mesa compiler/IR3 static archives (upstream MESA_COMPILER_ARCHIVES).
MESA_ARCHIVES = (
    'src/freedreno/ir3/libfreedreno_ir3.a', 'src/freedreno/isa/libir3encode.a',
    'src/freedreno/isa/libir3decode.a', 'src/freedreno/common/libfreedreno_common.a',
    'src/freedreno/fdl/libfreedreno_layout.a', 'src/compiler/spirv/libvtn.a', 'src/compiler/nir/libnir.a',
    'src/compiler/libcompiler.a', 'src/compiler/isaspec/libisaspec.a', 'src/util/libmesa_util.a',
    'src/c11/impl/libmesa_util_c11.a', 'src/util/libmesa_util_simd.a', 'src/util/blake3/libblake3.a',
    'src/util/libxmlconfig.a')
MESA_OPTIONS = (
    '-Dbuildtype=release', '-Dwrap_mode=nodownload', '-Dgallium-drivers=', '-Dvulkan-drivers=', '-Dplatforms=',
    '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled', '-Dopengl=false', '-Dgles1=disabled',
    '-Dgles2=disabled', '-Dllvm=disabled', '-Dshared-glapi=disabled', '-Dxmlconfig=disabled',
    '-Dshader-cache=disabled', '-Dtools=freedreno', '-Dbuild-tests=false', '-Dvideo-codecs=', '-Dvulkan-layers=',
    '-Dlibunwind=disabled', '-Dlmsensors=disabled', '-Dvalgrind=disabled', '-Dexpat=disabled',
    '-Dzstd=disabled', '-Db_ndebug=true', '-Dfreedreno-kmds=')
REMOTE = r'''#!/bin/bash
# Runs on the macOS build host in a fresh directory holding inputs.tgz.
set -euo pipefail
W=$(cd "$(dirname "$0")" && pwd); cd "$W"
tar xzf inputs.tgz
export DEVELOPER_DIR=%(developer)s
export PATH="$HOME/venvs/nativemetal/bin:$HOME/.cargo/bin:/opt/homebrew/bin:$PATH"
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
CC=$(xcrun --sdk iphoneos -f clang); CXX=$(xcrun --sdk iphoneos -f clang++)
AR=$(xcrun --sdk iphoneos -f ar); STRIP=$(xcrun --sdk iphoneos -f strip)
T=%(triple)s
PY=$HOME/venvs/nativemetal/bin/python
$PY -c "import mesonbuild" 2>/dev/null || $HOME/venvs/nativemetal/bin/pip -q install meson
# GNU bison 3.8.2 (macOS ships 2.3), as upstream pins it: built once into the venv prefix.
if ! "$HOME/venvs/nativemetal/bin/bison" --version 2>/dev/null | grep -q '3\.8\.2'; then
  curl -sSfL %(bison_url)s -o bison.tar.xz
  echo "%(bison_sha256)s  bison.tar.xz" | shasum -a 256 -c - >/dev/null
  tar xJf bison.tar.xz
  (cd bison-3.8.2 && ./configure --prefix="$HOME/venvs/nativemetal" >/dev/null && make -j8 >/dev/null 2>&1 && make install >/dev/null)
fi
# 1. Mesa compiler archives.
cat > mesa.cross <<CROSS
[binaries]
c = ['$CC', '-target', '$T', '-isysroot', '$SDK']
cpp = ['$CXX', '-target', '$T', '-isysroot', '$SDK']
objc = ['$CC', '-target', '$T', '-isysroot', '$SDK']
ar = '$AR'
strip = '$STRIP'
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
CROSS
$PY -m mesonbuild.mesonmain setup mesa-build mesa --cross-file mesa.cross %(mesa_options)s > mesa-setup.log 2>&1 || { tail -40 mesa-setup.log; exit 1; }
ninja -C mesa-build %(mesa_archives)s > mesa-build.log 2>&1 || { tail -40 mesa-build.log; exit 1; }
# 2. NativeMetal.
cd nativemetal
export IPHONEOS_DEPLOYMENT_TARGET=18.0 SDKROOT="$SDK"
cargo build --release --target %(rust_triple)s -p native-metal-v2-ffi --target-dir ../cargo-target > ../cargo.log 2>&1 || { tail -40 ../cargo.log; exit 1; }
cd ..
RUST=cargo-target/%(rust_triple)s/release/libnative_metal_v2_ffi.a
CXXF=(-target $T -isysroot "$SDK" -O3 -DNDEBUG -fno-exceptions -fno-cxx-exceptions -fno-unwind-tables
      -fno-asynchronous-unwind-tables -fno-rtti -fno-stack-protector -fvisibility-inlines-hidden)
CF=(-target $T -isysroot "$SDK" -O3 -DNDEBUG -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables
    -fno-stack-protector)
N=nativemetal; M=mesa; MB=mesa-build
MESAINC=(-isystem $M/include -isystem $M/src -isystem $M/src/compiler -isystem $M/src/compiler/nir
         -isystem $M/src/compiler/spirv -isystem $M/src/freedreno -isystem $M/src/freedreno/common
         -isystem $M/src/freedreno/ir3 -isystem $MB/src -isystem $MB/src/compiler -isystem $MB/src/compiler/nir
         -isystem $MB/src/compiler/spirv -isystem $MB/src/freedreno/ir3 -isystem $MB/src/freedreno/isa)
MESADEF=(-DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DNDEBUG -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0
         -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1)
mkdir -p objs
PM4=(); for s in $N/cpp/pm4-a740/src/*.cpp; do o=objs/pm4_$(basename ${s%%.cpp}).o
  $CXX "${CXXF[@]}" -std=c++20 -Wall -Wextra -Werror -I $N/schema/include -I $N/cpp/pm4-a740/include \
    -I $N/cpp/pm4-a740/third_party/mesa-registers/generated -I $N/cpp/pm4-a740/third_party/mesa-registers -c $s -o $o
  PM4+=($o); done
$AR rcs libpm4_a740.a "${PM4[@]}"
SHIM=(); for s in $N/cpp/compiler-shim/src/*.c $N/cpp/compiler-shim/src/*.cpp; do [ -f "$s" ] || continue
  o=objs/shim_$(basename $s).o
  if [ "${s##*.}" = c ]; then $CC "${CF[@]}" -std=c11 -DNM_COMPILER_HAS_MESA=1 "${MESADEF[@]}" -I $N/schema/include \
      -I $N/cpp/compiler-shim/include "${MESAINC[@]}" -c $s -o $o
  else $CXX "${CXXF[@]}" -std=c++20 -DNM_COMPILER_HAS_MESA=1 "${MESADEF[@]}" -I $N/schema/include \
      -I $N/cpp/compiler-shim/include "${MESAINC[@]}" -c $s -o $o; fi
  SHIM+=($o); done
[ ${#SHIM[@]} -gt 0 ] && $AR rcs libcompiler_shim.a "${SHIM[@]}"
AIR=(); for s in $N/cpp/air-to-nir/src/*.cpp; do o=objs/air_$(basename ${s%%.cpp}).o
  $CXX "${CXXF[@]}" -std=c++20 -Wall -Wextra -Werror -DNM_AIR_HAS_MESA=1 "${MESADEF[@]}" -I $N/schema/include \
    -I $N/cpp/air-to-nir/include -I $N/cpp/air-to-nir/src "${MESAINC[@]}" -c $s -o $o
  AIR+=($o); done
$AR rcs libair_to_nir.a "${AIR[@]}"
# 3. The bundle (iOS: flat layout).
B=NativeAdrenoMetal.bundle; rm -rf $B; mkdir -p $B
MESALIBS=(); for a in %(mesa_archives)s; do MESALIBS+=($MB/$a); done
$CXX "${CXXF[@]}" -fno-objc-exceptions -fno-objc-arc-exceptions -fno-objc-msgsend-selector-stubs -std=c++20 \
  -fobjc-arc -Wno-deprecated-declarations -bundle -I $N/schema/include -I $N/objc/NativeAdrenoMetalV2 \
  -I $N/cpp/air-to-nir/include -x objective-c++ $N/objc/NativeAdrenoMetalV2/*.mm -x none \
  $RUST libpm4_a740.a $( [ -f libcompiler_shim.a ] && echo libcompiler_shim.a ) libair_to_nir.a "${MESALIBS[@]}" \
  -Wl,-dead_strip -Wl,-map,NativeAdrenoMetal.map -lobjc -lz \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework QuartzCore \
  -o $B/NativeAdrenoMetal > link.log 2>&1 || { grep -E "error|undefined|Undefined" link.log | head -60; exit 1; }
$STRIP -x $B/NativeAdrenoMetal
cat > $B/Info.plist <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>%(identifier)s</string>
<key>CFBundleExecutable</key><string>NativeAdrenoMetal</string>
<key>CFBundlePackageType</key><string>BNDL</string>
<key>CFBundleVersion</key><string>1</string>
<key>CFBundleShortVersionString</key><string>1</string>
<key>NSPrincipalClass</key><string>NativeAdrenoMetalDevice</string>
<key>MinimumOSVersion</key><string>18.0</string>
</dict></plist>
PLIST
cp build-info.json $B/gpu-build.json
codesign --force --sign - --pagesize 4096 --identifier %(identifier)s $B
codesign --verify --strict $B
codesign --display --verbose=4 $B 2>&1 | grep -E '^(CDHash|Page size)='
otool -L $B/NativeAdrenoMetal | tail -n +2
tar czf bundle.tgz $B
echo BUILD-OK
'''


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], check=True, **kw)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def native_metal() -> Path:
    url, pin, patch = NATIVE_METAL
    path = CACHE / 'NativeMetal'
    if not (path / '.git').is_dir():
        run(['git', 'clone', '-q', url, path])
    head = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=path, capture_output=True, text=True).stdout.strip()
    if head != pin:
        raise SystemExit(f'NativeMetal checkout is at {head}, expected {pin}')
    run(['git', 'checkout', '-q', '--force', 'HEAD'], cwd=path)
    run(['git', 'clean', '-qfd', '-e', 'target/'], cwd=path)
    run(['git', 'apply', '--whitespace=nowarn', PATCHES / patch], cwd=path)
    return path


def mesa() -> Path:
    path = CACHE / 'mesa-work'
    head = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=path, capture_output=True, text=True).stdout.strip()
    if head != MESA_COMMIT:
        raise SystemExit(f'{path} is at {head}, expected {MESA_COMMIT}')
    run(['git', 'checkout', '-q', '--force', 'HEAD'], cwd=path)
    for name in MESA_PATCHES:
        run(['git', 'apply', '--whitespace=nowarn', PATCHES / 'mesa' / f'{name}.patch'], cwd=path)
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('out', type=Path)
    parser.add_argument('--remote')
    parser.add_argument('--keep-remote', action='store_true')
    args = parser.parse_args()
    nm, ms = native_metal(), mesa()
    nm_rev = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=nm, capture_output=True, text=True,
                            check=True).stdout.strip()
    info = {
        'backend': 'native_adreno', 'driver': 'NativeAdrenoMetalV2', 'driver_rev': nm_rev,
        'driver_patch_sha256': sha(PATCHES / NATIVE_METAL[2]), 'target': TRIPLE, 'chip': 'Adreno 610 (0x06010000)',
        'os': 'iPadOS 18.7.12 (22H390)', 'mesa_compiler_commit': MESA_COMMIT,
        'mesa_patches_sha256': {n: sha(PATCHES / 'mesa' / f'{n}.patch') for n in MESA_PATCHES},
        'm2v_runtime': False, 'turnip_runtime': False, 'page_size': 4096,
    }
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        (work / 'build-info.json').write_text(json.dumps(info, indent=2) + '\n')
        with tarfile.open(work / 'inputs.tgz', 'w:gz') as tar:
            def keep(t):
                parts = Path(t.name).parts
                return None if ('.git' in parts or 'target' in parts[:2]) else t
            tar.add(nm, 'nativemetal', filter=keep)
            # mesa-work is a sparse checkout of the directories upstream records for this pin
            # (UniXNU scripts/data/adreno-compiler-inputs.json sparse_directories).
            tar.add(ms, 'mesa', filter=keep)
            tar.add(work / 'build-info.json', 'build-info.json')
        script = REMOTE % {
            'developer': shlex.quote(DEVELOPER), 'triple': TRIPLE, 'rust_triple': RUST_TRIPLE,
            'identifier': IDENTIFIER, 'mesa_options': ' '.join(MESA_OPTIONS),
            'bison_url': BISON[0], 'bison_sha256': BISON[1],
            'mesa_archives': ' '.join(MESA_ARCHIVES)}
        (work / 'build.sh').write_text(script)
        if args.remote is None:
            if sys.platform != 'darwin':
                raise SystemExit('needs macOS with Xcode, or --remote')
            result = subprocess.run(['bash', str(work / 'build.sh')], capture_output=True, text=True)
            sys.stdout.write(result.stdout[-6000:])
            sys.stderr.write(result.stderr[-6000:])
            if result.returncode or 'BUILD-OK' not in result.stdout:
                raise SystemExit(f'build failed ({result.returncode})')
            out = result.stdout
            bundle_tgz = work / 'bundle.tgz'
        else:
            ssh = ['ssh', '-o', 'BatchMode=yes', args.remote]
            rdir = subprocess.run(ssh + ['mktemp -d'], check=True, capture_output=True, text=True).stdout.strip()
            try:
                run(['scp', '-q', '-o', 'BatchMode=yes', work / 'inputs.tgz', work / 'build.sh', f'{args.remote}:{rdir}/'])
                result = subprocess.run(ssh + [f'bash {shlex.quote(rdir)}/build.sh'], capture_output=True, text=True)
                sys.stdout.write(result.stdout[-6000:])
                sys.stderr.write(result.stderr[-6000:])
                if result.returncode or 'BUILD-OK' not in result.stdout:
                    raise SystemExit(f'remote build failed ({result.returncode})')
                out = result.stdout
                bundle_tgz = work / 'bundle.tgz'
                run(['scp', '-q', '-o', 'BatchMode=yes', f'{args.remote}:{rdir}/bundle.tgz', bundle_tgz])
            finally:
                if not args.keep_remote:
                    subprocess.run(ssh + [f'rm -rf {shlex.quote(rdir)}'], check=False)
        with tarfile.open(bundle_tgz) as tar:
            tar.extractall(args.out, filter='data')
    exe = args.out / 'NativeAdrenoMetal.bundle/NativeAdrenoMetal'
    fields = dict(line.split('=', 1) for line in out.splitlines() if line.startswith(('CDHash=', 'Page size=')))
    if fields.get('Page size') != '4096' or len(fields.get('CDHash', '')) != 40:
        raise SystemExit(f'unexpected signature: {fields}')
    receipt = {**info, 'cdhash': fields['CDHash'], 'signed_executable_sha256': sha(exe),
               'executable_bytes': exe.stat().st_size}
    (args.out / 'bundle-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps({k: receipt[k] for k in ('cdhash', 'signed_executable_sha256', 'executable_bytes')}))


if __name__ == '__main__':
    main()
