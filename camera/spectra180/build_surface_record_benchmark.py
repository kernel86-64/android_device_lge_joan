#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compile the Camera2 Surface benchmark without invoking Soong."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--ndk', required=True, type=Path)
parser.add_argument('--android', required=True, type=Path)
parser.add_argument('--output', required=True, type=Path)
args = parser.parse_args()
compiler = args.ndk / 'toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang++'
binder = args.android / 'out/target/product/joan/system/lib64/libbinder_ndk.so'
source = Path(__file__).resolve().with_name('surface_record_benchmark.cpp')
for path in [compiler, binder, source]:
    if not path.is_file():
        parser.error(f'missing existing build prerequisite: {path}')
args.output.parent.mkdir(parents=True, exist_ok=True)
subprocess.run([
    str(compiler), '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
    '-static-libstdc++', str(source), '-lcamera2ndk', '-lmediandk',
    '-lnativewindow', str(binder), '-o', str(args.output)
], check=True)
print(args.output)
