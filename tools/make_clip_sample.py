"""造一份"故意不健康"的复采样 SigMF：贴着 0 dBFS 的方波 + IQ 两路差 10 dB。

用途是数据健康卡片的取证：卡片必须真的报红，而不是数字对了但阈值接错。
"""
import json
import os

import numpy as np

N = 1_000_000
FS = 2_000_000

k = np.arange(N, dtype=np.float64)
# 1 kHz 方波，幅度 0.999 → 大量样本贴顶；Q 路只有 0.3 倍 → IQ 不平衡约 10.5 dB
sq = 0.999 * np.sign(np.sin(2.0 * np.pi * 1000.0 * k / FS))
iq = np.empty(2 * N, dtype=np.float32)
iq[0::2] = sq
iq[1::2] = 0.3 * sq

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
base = os.path.join(root, "build", "clip_test")
with open(base + ".sigmf-data", "wb") as f:
    f.write(iq.tobytes())
meta = {
    "global": {
        "core:datatype": "cf32_le",
        "core:sample_rate": FS,
        "core:version": "1.0.0",
        "core:description": "data health: clipping + IQ imbalance",
        "core:author": "SpectraScope test",
    },
    "captures": [{"core:sample_start": 0, "core:frequency": 1_626_000_000}],
    "annotations": [],
}
with open(base + ".sigmf-meta", "w", encoding="utf-8") as f:
    json.dump(meta, f, ensure_ascii=False, indent=2)
print("saved", base, os.path.getsize(base + ".sigmf-data"), "bytes")
