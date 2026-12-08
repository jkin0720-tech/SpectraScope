#!/usr/bin/env python3
"""生成结构仿真的铱星（Iridium）下行信号，写成 SigMF（cf32_le）。

为什么是合成的：公开的真实铱星 IQ 数据集（Mendeley 4.7 GB / Zenodo 3 GB 起）在本机
下载速率只有 10–13 KB/s，sigidwiki 403、archive.org 不通。所以这里按公开文献的物理层
参数合成一份「结构正确」的数据，用于验证解析/频谱/瀑布链路；它不是真实采集，不能用于
任何结论性的信号分析。

参数取自公开文献（IridiumRF-MR, MDPI Sensors 26(20):6418）：
  - 用户链路 1616.0–1626.5 MHz；单工段 1626.0–1626.5 MHz 分 12 个信道，每信道 41.67 kHz
  - 信道 7 = Ring Alert，标称中心 1626.270833 MHz；信道 11 = Primary Message，1626.4375 MHz
  - TDMA 帧 90 ms；单工下行时隙标称 20.32 ms，实际 6.5–20.32 ms；双工时隙 8.28 ms
  - 基带符号率 25 ksym/s；每个突发 = 未调单音 + BPSK 独立数据 + QPSK 数据
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path

import numpy as np

FS = 2_000_000            # 2 MS/s，与 gr-iridium 的常用录制一致
SYM_RATE = 25_000         # 25 ksym/s
SPS = FS // SYM_RATE       # 80 samples/symbol
FRAME_S = 0.090           # TDMA 帧 90 ms
CENTER_HZ = 1_626_270_833  # Ring Alert 信道 7 中心


def rrc_like(x: np.ndarray) -> np.ndarray:
    """频域升余弦近似：把带宽限制在符号率附近，近似 RRC 成形。"""
    n = x.size
    spec = np.fft.fftshift(np.fft.fft(x))
    f = np.fft.fftshift(np.fft.fftfreq(n, d=1.0 / FS))
    # 过渡带从 0.6*Rs 到 1.0*Rs
    bw = SYM_RATE
    mask = np.clip((bw - np.abs(f)) / (0.4 * bw), 0.0, 1.0)
    return np.fft.ifft(np.fft.ifftshift(spec * mask))


def make_burst(rng: np.random.Generator, duration_s: float) -> np.ndarray:
    """一个突发的复基带波形：单音前导 + BPSK + QPSK，长度 = duration_s * FS。"""
    n_sym = max(8, int(duration_s * SYM_RATE))
    sym = np.zeros(n_sym, dtype=np.complex128)
    n_tone = max(4, n_sym // 10)          # 未调单音
    n_bpsk = max(4, n_sym // 4)           # BPSK 段
    sym[:n_tone] = 1.0 + 0.0j
    sym[n_tone:n_tone + n_bpsk] = rng.choice([-1.0, 1.0], n_bpsk)
    n_qpsk = n_sym - n_tone - n_bpsk
    sym[n_tone + n_bpsk:] = (rng.choice([-1.0, 1.0], n_qpsk)
                             + 1j * rng.choice([-1.0, 1.0], n_qpsk)) / np.sqrt(2.0)
    up = np.repeat(sym, SPS)
    return rrc_like(up)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--out", type=Path, default=Path("testdata/iridium_demo.sigmf-data"))
    ap.add_argument("--seconds", type=float, default=12.0)
    ap.add_argument("--snr-db", type=float, default=10.0)
    ap.add_argument("--seed", type=int, default=20261205)
    args = ap.parse_args()

    rng = np.random.default_rng(args.seed)
    n_total = int(args.seconds * FS)
    iq = np.zeros(n_total, dtype=np.complex64)

    frame_len = int(FRAME_S * FS)               # 180000
    n_frames = int(np.ceil(args.seconds / FRAME_S))
    annotations = []

    # 单工信道：Ring Alert(0 Hz) 与 Primary Message(+166.667 kHz)，另有几个双工信道的短突发
    channels = [
        (0.0, 1_626_270_833, "Ring Alert ch7", 0.92, (0.0065, 0.02032)),
        (166_666.67, 1_626_437_500, "Primary Message ch11", 0.85, (0.0065, 0.02032)),
        (-333_333.33, 1_625_937_500, "duplex", 0.35, (0.00828, 0.00828)),
        (-668_000.0, 1_625_602_833, "duplex", 0.30, (0.00828, 0.00828)),
        (533_000.0, 1_626_803_833, "duplex", 0.25, (0.00828, 0.00828)),
    ]

    amp = 10 ** (args.snr_db / 20.0) * 0.02   # 与噪声底配合到目标 SNR
    for fi in range(n_frames):
        f0 = fi * frame_len
        # 多普勒：整段缓慢漂移（模拟卫星过顶）
        doppler = 300.0 * np.sin(2 * np.pi * fi / max(1, n_frames))
        for offset_hz, abs_hz, label, prob, (dmin, dmax) in channels:
            if rng.random() > prob:
                continue
            dur = float(rng.uniform(dmin, dmax))
            sig = make_burst(rng, dur)
            start = f0 + int(rng.integers(0, max(1, frame_len - sig.size)))
            if start + sig.size > n_total:
                continue
            n = sig.size
            t = np.arange(n) / FS
            fc = offset_hz + doppler
            carrier = np.exp(2j * np.pi * fc * t)
            iq[start:start + n] += (amp * sig * carrier).astype(np.complex64)
            annotations.append({
                "core:sample_start": int(start),
                "core:sample_count": int(n),
                "core:freq_lower_edge": float(CENTER_HZ + offset_hz - SYM_RATE / 2),
                "core:freq_upper_edge": float(CENTER_HZ + offset_hz + SYM_RATE / 2),
                "core:label": label,
            })

    # 复高斯噪声：总功率归一化到 SNR 口径
    noise_std = amp / np.sqrt(2.0) / 10 ** (args.snr_db / 20.0) * np.sqrt(2.0) * 6.0
    noise = (rng.standard_normal(n_total) + 1j * rng.standard_normal(n_total)) * (noise_std / np.sqrt(2.0))
    iq += noise.astype(np.complex64)

    peak = float(np.max(np.abs(iq)))
    if peak > 0.999:  # 防止削波，保持谱干净
        iq *= np.float32(0.98 / peak)

    out = args.out
    out.parent.mkdir(parents=True, exist_ok=True)
    iq.astype("<c8").tofile(out)

    meta = {
        "global": {
            "core:datatype": "cf32_le",
            "core:sample_rate": FS,
            "core:version": "1.0.0",
            "core:recorder": "SpectraScope synthetic generator",
            "core:num_channels": 1,
            "core:description": (
                "SYNTHETIC Iridium-like downlink (Ring Alert ch7 + Primary Message ch11 + "
                "duplex bursts). Physics per public literature; NOT a real capture."
            ),
            "core:hw": "synthetic",
        },
        "captures": [{
            "core:sample_start": 0,
            "core:frequency": CENTER_HZ,
            "core:datetime": "2026-12-05T14:50:00Z",
        }],
        "annotations": annotations[:4000],
    }
    meta_path = out.with_suffix(".sigmf-meta") if out.suffix != ".sigmf-data" else \
        out.parent / (out.name[:-len(".sigmf-data")] + ".sigmf-meta")
    meta_path.write_text(json.dumps(meta, indent=2, ensure_ascii=False), encoding="utf-8")

    print(f"data   : {out}  ({out.stat().st_size / 1e6:.1f} MB, {n_total} 复样本, {args.seconds:.1f} s)")
    print(f"meta   : {meta_path}")
    print(f"bursts : {len(annotations)} 个（已写入 annotations 前 4000 条）")
    print(f"peak   : {peak:.3f}  削波: 无")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
