#!/usr/bin/env python3
"""生成"高采样率探针" SigMF 文件：一个偏离中心 1 MHz 的单音 + 弱噪声。

用途：验证 hop = fs/60 超过 FFT 上限时会发生什么（2 MS/s 覆盖 98%、10 MS/s 靠
fftN=262144 才够、20 MS/s 仍不够 → 文件卡黄字提示"每行只覆盖 X%"）。

    python tools/gen_rate_probe.py --rate 10e6 --seconds 2 --out build/hi10m

产物是 <out>.sigmf-data / <out>.sigmf-meta。10 MS/s × 2 s ≈ 160 MB，别入库。
"""
import argparse
import json
import os

import numpy as np


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--rate", type=float, default=10e6, help="采样率 Hz")
    ap.add_argument("--seconds", type=float, default=2.0)
    ap.add_argument("--center", type=float, default=1.62e9)
    ap.add_argument("--tone-offset", type=float, default=1e6, help="单音相对中心频率的偏移")
    ap.add_argument("--out", default="build/hi10m")
    args = ap.parse_args()

    fs = args.rate
    n = int(round(fs * args.seconds))
    rng = np.random.default_rng(7)
    i = np.arange(n, dtype=np.float64)
    tone = 0.3 * np.exp(2j * np.pi * args.tone_offset * i / fs)
    noise = 0.003 * (rng.standard_normal(n) + 1j * rng.standard_normal(n))
    iq = np.empty(2 * n, dtype=np.float32)
    iq[0::2] = (tone + noise).real
    iq[1::2] = (tone + noise).imag
    iq.astype(np.float32).tofile(args.out + ".sigmf-data")

    meta = {
        "global": {
            "core:datatype": "cf32_le",
            "core:sample_rate": fs,
            "core:version": "1.0.0",
            "core:description": f"{fs/1e6:.0f} MS/s rate probe",
        },
        "captures": [{"core:sample_start": 0, "core:frequency": args.center}],
        "annotations": [],
    }
    with open(args.out + ".sigmf-meta", "w", encoding="utf-8") as f:
        json.dump(meta, f, indent=1)
    print(f"{args.out}.sigmf-data {os.path.getsize(args.out + '.sigmf-data')} B, {n} 样本")


if __name__ == "__main__":
    main()
