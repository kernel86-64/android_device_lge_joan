#!/usr/bin/env python3
"""Build the matched joan camera bundle without running Soong.

Requires an already patched libcamera checkout, Android NDK r30, AOSP sources,
libexif-0.6.25.tar.xz, meson/ninja/CMake/pkg-config/make/PyYAML/Jinja2/PLY.
All build products go in --build; --output is a new staging bundle, not a phone.
"""
import argparse
import concurrent.futures
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--source', required=True, type=Path)
p.add_argument('--android', required=True, type=Path)
p.add_argument('--ndk', required=True, type=Path)
p.add_argument('--exif-tar', required=True, type=Path)
p.add_argument('--build', required=True, type=Path)
p.add_argument('--output', required=True, type=Path)
p.add_argument('--jobs', type=int, default=4)
a = p.parse_args()
if not 1 <= a.jobs <= 8:
    p.error('Use 1..8 jobs for this host')
for name in ('source', 'android', 'ndk', 'exif_tar', 'build', 'output'):
    setattr(a, name, getattr(a, name).resolve())
if a.output.exists():
    p.error('--output must not already exist; inspect the new bundle before replacing prebuilts')
a.build.mkdir(parents=True, exist_ok=True)
deps = a.build / 'deps'
(deps / 'lib/pkgconfig').mkdir(parents=True, exist_ok=True)
tools = a.ndk / 'toolchains/llvm/prebuilt/linux-x86_64/bin'
cc = tools / 'aarch64-linux-android29-clang'
cxx = tools / 'aarch64-linux-android29-clang++'
env = dict(os.environ, CC=str(cc), CXX=str(cxx), AR=str(tools/'llvm-ar'),
           RANLIB=str(tools/'llvm-ranlib'), STRIP=str(tools/'llvm-strip'), CFLAGS='-O2 -fPIC')
def run(args, cwd=None):
    subprocess.run([str(v) for v in args], cwd=cwd, env=env, check=True)
def pc(name, version, includes):
    (deps / f'lib/pkgconfig/{name}.pc').write_text(
        f'prefix={deps}\nlibdir=${{prefix}}/lib\nName: {name}\n'
        f'Description: joan NDK static dependency\nVersion: {version}\n'
        f'Libs: -L${{libdir}} -l{name.removeprefix("lib")}\n'
        f'Cflags: -I{includes}\n')

# Rebuild JPEG with the NDK: AOSP LTO archives can use incompatible LLVM IR.
jpeg = a.android / 'external/libjpeg-turbo'
bp = (jpeg/'Android.bp').read_text()
common = re.search(r'srcs: \[(.*?)\]', bp, re.S).group(1)
arm64 = bp.split('        arm64: {', 1)[1].split('        x86:', 1)[0]
neon = re.search(r'srcs: \[(.*?)\]', arm64, re.S).group(1)
names = re.findall(r'"([^"\n]+\.c)"', common + neon)
obj = a.build / 'jpeg-obj'
obj.mkdir(exist_ok=True)
def jpeg_object(name):
    target = obj / (name.replace('/', '_')+'.o')
    run([cc, '-c', '-O3', '-fPIC', '-DWITH_SIMD', '-DNO_GETENV', '-DNEON_INTRINSICS',
         '-I'+str(jpeg), '-I'+str(jpeg/'simd/arm'), jpeg/name, '-o', target])
    return target
with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as pool:
    objects = list(pool.map(jpeg_object, names))
archive = deps/'lib/libjpeg.a'
archive.unlink(missing_ok=True)
run([tools/'llvm-ar', 'rcs', archive, *objects])
pc('libjpeg', '2.1.5.1', jpeg)

# The stock libyuv CMake target is static PIC and dispatches NEON at runtime.
yuv = a.android/'external/libyuv'
run(['cmake', '-S', yuv, '-B', a.build/'yuv',
     '-DCMAKE_TOOLCHAIN_FILE='+str(a.ndk/'build/cmake/android.toolchain.cmake'),
     '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=29', '-DCMAKE_BUILD_TYPE=Release',
     '-DUNIT_TEST=OFF'])
run(['cmake', '--build', a.build/'yuv', '--target', 'yuv', '--parallel', a.jobs])
shutil.copy2(a.build/'yuv/libyuv.a', deps/'lib/libyuv.a')
pc('libyuv', '0.0.0', yuv/'include')

# https://github.com/libexif/libexif/releases/tag/v0.6.25
expected = '62f74cf3bf673a6e24d2de68f6741643718541f83aca5947e76e3978c25dce83'
if hashlib.sha256(a.exif_tar.read_bytes()).hexdigest() != expected:
    raise SystemExit('Wrong libexif release checksum')
exif_src = a.build/'sources/libexif-0.6.25'
if not exif_src.exists():
    exif_src.parent.mkdir(exist_ok=True)
    with tarfile.open(a.exif_tar) as tar:
        tar.extractall(exif_src.parent, filter='data')
exif_obj = a.build/'exif'
exif_obj.mkdir(exist_ok=True)
run([exif_src/'configure', '--host=aarch64-linux-android', '--prefix='+str(deps),
     '--disable-shared', '--enable-static', '--disable-nls', '--disable-docs'], exif_obj)
run(['make', '-j'+str(a.jobs)], exif_obj)
run(['make', 'install'], exif_obj)

cross = a.build/'cross.ini'
cross.write_text(
    '[binaries]\n'+''.join(f'{key} = {str(value)!r}\n' for key, value in {
        'c': cc, 'cpp': cxx, 'ar': tools/'llvm-ar', 'strip': tools/'llvm-strip',
        'pkg-config': shutil.which('pkg-config'), 'cmake': shutil.which('cmake')}.items())+
    "[host_machine]\nsystem = 'android'\ncpu_family = 'aarch64'\ncpu = 'aarch64'\nendian = 'little'\n"
    f"[properties]\nneeds_exe_wrapper = true\npkg_config_libdir = ['{deps}/lib/pkgconfig']\n"
    "[built-in options]\ncpp_link_args = ['-static-libstdc++']\n")
flags = ['--prefix=/vendor', '--libdir=lib64', '--libexecdir=bin', '--sysconfdir=etc',
         '--datadir=etc', '--buildtype=release', '-Dpipelines=simple', '-Dipas=softisp',
         '-Dandroid=enabled', '-Dandroid_platform=generic', '-Dcam=disabled', '-Dqcam=disabled',
         '-Dgstreamer=disabled', '-Dpycamera=disabled', '-Ddocumentation=disabled', '-Dtest=false',
         '-Dtracing=disabled', '-Dlibdw=disabled', '-Dlibunwind=disabled', '-Dudev=disabled',
         '-Dsoftisp-gpu=disabled', '-Dlc-compliance=disabled', '-Dapps-output-dng=disabled']
setup = ['meson', 'setup', a.build/'build', a.source, '--cross-file', cross, *flags]
if (a.build/'build/meson-private/coredata.dat').exists():
    setup.append('--reconfigure')
run(setup)
run(['ninja', '-C', a.build/'build', '-j'+str(a.jobs)])
env['DESTDIR'] = str(a.build/'install')
# Install strips build RUNPATH (otherwise resource lookup treats /vendor as a
# build tree) and re-signs the final IPA after stripping it.
run(['meson', 'install', '-C', a.build/'build', '--no-rebuild', '--strip'])
stage = a.build/'install/vendor'
files = {
    'lib64/libcamera.so': 'lib64/libcamera.so',
    'lib64/libcamera-base.so': 'lib64/libcamera-base.so',
    'lib64/hw/camera.libcamera.so': 'lib64/libcamera-hal.so',
    'lib64/libcamera/ipa/ipa_softisp.so': 'lib64/libcamera/ipa/ipa_softisp.so',
    'lib64/libcamera/ipa/ipa_softisp.so.sign': 'lib64/libcamera/ipa/ipa_softisp.so.sign',
    'bin/libcamera/softisp_ipa_proxy': 'bin/libcamera/softisp_ipa_proxy',
}
for dest, source in files.items():
    target = a.output/dest
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(stage/source, target)
(a.output/'SHA256SUMS').write_text(''.join(
    f'{hashlib.sha256((a.output/path).read_bytes()).hexdigest()}  {path}\n' for path in files))
print('Review bundle in', a.output, '; no source prebuilts or device partitions were modified.')
