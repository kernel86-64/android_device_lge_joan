#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compile one native benchmark against an existing installed libcamera bundle."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--ndk', required=True, type=Path)
parser.add_argument('--android', required=True, type=Path)
parser.add_argument('--libcamera-source', required=True, type=Path)
parser.add_argument('--libcamera-build', required=True, type=Path,
                    help='Meson build directory containing generated include/libcamera')
parser.add_argument('--libcamera-install', required=True, type=Path,
                    help='Installed vendor directory containing lib64/libcamera.so')
parser.add_argument('--output', required=True, type=Path)
args = parser.parse_args()
compiler = args.ndk / 'toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++'
binder = args.android / 'out/target/product/joan/system/lib64/libbinder_ndk.so'
source = Path(__file__).resolve().with_name('record_benchmark.cpp')
for path in [compiler, binder, args.libcamera_source/'include/libcamera/camera.h',
             args.libcamera_build/'include/libcamera/libcamera.h',
             args.libcamera_install/'lib64/libcamera.so']:
    if not path.is_file():
        parser.error(f'missing existing build prerequisite: {path}')
args.output.parent.mkdir(parents=True, exist_ok=True)
subprocess.run([
    str(compiler), '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
    '-static-libstdc++', '-I'+str(args.libcamera_source/'include'),
    '-I'+str(args.libcamera_build/'include'), str(source),
    '-L'+str(args.libcamera_install/'lib64'), '-lcamera', '-lcamera-base',
    '-lmediandk', str(binder), '-o', str(args.output)
], check=True)
print(args.output)
