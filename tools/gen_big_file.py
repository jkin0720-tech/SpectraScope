#!/usr/bin/env python3
"""生成 M0-5 压测用的定长大文件（默认 10 GB，内容全 0）。

用法：
    python tools/gen_big_file.py [--size-gb 10] [--path build/big10g.ci16]

为什么要把生成脚本入库：10 GB 文件不该跟着仓库走，但压测结论必须可复现。
样本按 ci16（4 字节/样本）解释，10 GB ≈ 2684 Msample ≈ 268 s @ 10 MS/s。
"""
import argparse
import os
import time

parser = argparse.ArgumentParser()
parser.add_argument("--size-gb", type=float, default=10.0)
parser.add_argument("--path", default="build/big10g.ci16")
args = parser.parse_args()

size = int(args.size_gb * 1024 ** 3)
size -= size % (16 * 1024 * 1024)   # 对齐到整块
os.makedirs(os.path.dirname(args.path) or ".", exist_ok=True)

chunk = b"\x00" * (16 * 1024 * 1024)
t0 = time.time()
with open(args.path, "wb", buffering=0) as f:
    left = size
    while left > 0:
        f.write(chunk[: min(left, len(chunk))])
        left -= len(chunk)

dt = time.time() - t0
print(f"{args.path}: {os.path.getsize(args.path) / 1024 ** 3:.2f} GB, {dt:.1f} s, {size / dt / 1e9:.2f} GB/s")
print(f"样本数 (ci16): {size // 4}，@10 MS/s ≈ {size / 4 / 10e6:.0f} s")
