#!/usr/bin/env python3
"""
Pure-Python + NumPy ONNX parser and FP32 reference evaluator for global_isp.onnx.
Also computes per-layer activation/weight dynamic ranges for int8 quantization.
"""
import struct
import numpy as np


def _read_varint(buf, i):
    val = 0
    shift = 0
    while True:
        b = buf[i]
        i += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            return val, i
        shift += 7


def _iter_fields(buf):
    i = 0
    n = len(buf)
    while i < n:
        tag, i = _read_varint(buf, i)
        fn, wt = tag >> 3, tag & 7
        if wt == 0:
            v, i = _read_varint(buf, i)
        elif wt == 1:
            v = buf[i:i + 8]
            i += 8
        elif wt == 2:
            l, i = _read_varint(buf, i)
            v = buf[i:i + l]
            i += l
        elif wt == 5:
            v = buf[i:i + 4]
            i += 4
        else:
            raise ValueError(f"Unsupported protobuf wire type {wt}")
        yield fn, wt, v


def _parse_tensor(buf):
    dims = []
    dt = 0
    name = ""
    raw_data = None
    float_data = []
    int32_data = []
    int64_data = []
    for fn, wt, v in _iter_fields(buf):
        if fn == 1:
            if wt == 0:
                dims.append(v)
            else:
                j = 0
                while j < len(v):
                    d, j = _read_varint(v, j)
                    dims.append(d)
        elif fn == 2:
            dt = v
        elif fn == 4:
            if wt == 5:
                float_data.append(struct.unpack("<f", v)[0])
            else:
                float_data.extend(struct.unpack(f"<{len(v)//4}f", v))
        elif fn == 5:
            if wt == 0:
                int32_data.append(v)
            else:
                j = 0
                while j < len(v):
                    d, j = _read_varint(v, j)
                    int32_data.append(d)
        elif fn == 7:
            if wt == 0:
                int64_data.append(v if v < (1 << 63) else v - (1 << 64))
            else:
                j = 0
                while j < len(v):
                    d, j = _read_varint(v, j)
                    int64_data.append(d if d < (1 << 63) else d - (1 << 64))
        elif fn == 8:
            name = v.decode()
        elif fn == 9:
            raw_data = v

    dtype_map = {1: np.float32, 6: np.int32, 7: np.int64, 11: np.float64}
    dtype = dtype_map.get(dt, np.float32)
    if raw_data is not None:
        arr = np.frombuffer(raw_data, dtype=dtype).copy()
    elif dt == 1:
        arr = np.array(float_data, dtype=np.float32)
    elif dt == 7:
        arr = np.array(int64_data, dtype=np.int64)
    elif dt == 6:
        arr = np.array(int32_data, dtype=np.int32)
    else:
        arr = np.array([], dtype=dtype)
    if dims:
        arr = arr.reshape(dims)
    elif arr.size == 1:
        arr = arr.reshape(())
    return name, arr


def load_onnx_weights(path="/home/phh/Git/debayer/models/global_isp.onnx"):
    with open(path, "rb") as f:
        raw = f.read()
    graph_buf = None
    for fn, wt, v in _iter_fields(raw):
        if fn == 7:
            graph_buf = v
    inits = {}
    for fn, wt, v in _iter_fields(graph_buf):
        if fn == 5:
            name, arr = _parse_tensor(v)
            inits[name] = arr
    return inits


def conv2d_fp32(x, w, b=None, stride=1, pad=1, groups=1):
    # x: [1, Ci, H, W], w: [Co, Ci//g, kH, kW]
    _, ci, h, w_in = x.shape
    co, _, kh, kw = w.shape
    if pad > 0:
        xp = np.pad(x, ((0, 0), (0, 0), (pad, pad), (pad, pad)), mode="constant")
    else:
        xp = x
    oh = (h + 2 * pad - kh) // stride + 1
    ow = (w_in + 2 * pad - kw) // stride + 1
    if groups == 1:
        # Vectorized im2col via stride tricks
        s0, s1, s2, s3 = xp.strides
        cols = np.lib.stride_tricks.as_strided(
            xp,
            shape=(ci, kh, kw, oh, ow),
            strides=(s1, s2, s3, s2 * stride, s3 * stride),
        )
        out = np.tensordot(w, cols, axes=([1, 2, 3], [0, 1, 2]))[None, ...]
    else:
        out = np.zeros((1, co, oh, ow), dtype=np.float32)
        for g in range(groups):
            xg = xp[:, g:g + 1, :, :]
            s0, s1, s2, s3 = xg.strides
            cols = np.lib.stride_tricks.as_strided(
                xg, shape=(1, kh, kw, oh, ow),
                strides=(s1, s2, s3, s2 * stride, s3 * stride),
            )
            out[0, g] = np.tensordot(w[g:g + 1], cols, axes=([1, 2, 3], [0, 1, 2]))[0]
    if b is not None:
        out = out + b.reshape(1, -1, 1, 1)
    return out.astype(np.float32)


def silu(x):
    return x / (1.0 + np.exp(-np.clip(x, -60.0, 60.0)))


def run_global_isp_fp32(inits, img_global, noise_crop, gain_hint, record_stats=False):
    stats = {}

    def rec(name, t):
        if record_stats:
            stats[name] = {
                "shape": list(t.shape),
                "min": float(t.min()),
                "max": float(t.max()),
                "absmax": float(np.abs(t).max()),
                "p999": float(np.percentile(np.abs(t), 99.9)),
            }

    # Scene encoder preprocessing
    s1 = img_global[:, 0:4, :, :]
    s2 = img_global[:, 4:8, :, :]
    r1 = np.maximum(s1, 0.0)
    log_s1 = np.log1p(r1 * float(inits["val_24"])) / float(inits["val_25"])
    cat_scene = np.concatenate([s1, log_s1, s2], axis=1).astype(np.float32)
    rec("scene_in", cat_scene)

    scene_layers = [
        ("L0", "global_net.scene_enc.0.net.0", 2),
        ("L1", "global_net.scene_enc.0.net.2", 1),
        ("L2", "global_net.scene_enc.1.net.0", 2),
        ("L3", "global_net.scene_enc.1.net.2", 1),
        ("L4", "global_net.scene_enc.2.net.0", 2),
        ("L5", "global_net.scene_enc.2.net.2", 1),
        ("L6", "global_net.scene_enc.3.net.0", 2),
        ("L7", "global_net.scene_enc.3.net.2", 1),
        ("L8", "global_net.scene_enc.4", 2),
    ]
    x = cat_scene
    for tag, prefix, st in scene_layers:
        x = conv2d_fp32(x, inits[f"{prefix}.weight"], inits[f"{prefix}.bias"], stride=st, pad=1)
        rec(f"{tag}_conv", x)
        x = silu(x)
        rec(f"{tag}_silu", x)
    silu_8 = x

    # Noise encoder preprocessing
    hp = conv2d_fp32(noise_crop, inits["global_net.hp_kernel"], stride=1, pad=1, groups=4)
    hp_abs = np.abs(hp) * float(inits["val_57"])
    hp_sq = hp * hp
    hp_log = np.log1p(hp_sq * float(inits["val_58"]))
    cat_noise = np.concatenate([noise_crop, hp_abs, hp_log], axis=1).astype(np.float32)
    rec("noise_in", cat_noise)

    noise_layers = [
        ("N0", "global_net.noise_enc.0.net.0", 2),
        ("N1", "global_net.noise_enc.0.net.2", 1),
        ("N2", "global_net.noise_enc.1.net.0", 2),
        ("N3", "global_net.noise_enc.1.net.2", 1),
        ("N4", "global_net.noise_enc.2.net.0", 2),
        ("N5", "global_net.noise_enc.2.net.2", 1),
        ("N6", "global_net.noise_enc.3", 2),
    ]
    y = cat_noise
    for tag, prefix, st in noise_layers:
        y = conv2d_fp32(y, inits[f"{prefix}.weight"], inits[f"{prefix}.bias"], stride=st, pad=1)
        rec(f"{tag}_conv", y)
        y = silu(y)
        rec(f"{tag}_silu", y)
    silu_16 = y

    # Heads
    m_s = silu_8.mean(axis=(2, 3))
    std_s = np.sqrt(((silu_8 - m_s[:, :, None, None]) ** 2).mean(axis=(2, 3)) + float(inits["val_42"]))
    cat_1 = np.concatenate([m_s, std_s], axis=1)
    log_rgb = np.log(r1.mean(axis=(2, 3)) + float(inits["val_45"]))
    cat_2 = np.concatenate([cat_1, log_rgb], axis=1)

    awb_h = silu(cat_2 @ inits["global_net.awb_head.0.weight"].T + inits["global_net.awb_head.0.bias"])
    awb_out = awb_h @ inits["global_net.awb_head.2.weight"].T + inits["global_net.awb_head.2.bias"]
    awb_log_gains = np.clip(awb_out, float(inits["val_48"]), float(inits["val_50"]))

    m_n = silu_16.mean(axis=(2, 3))
    std_n = np.sqrt(((silu_16 - m_n[:, :, None, None]) ** 2).mean(axis=(2, 3)) + float(inits["val_42"]))
    cat_4 = np.concatenate([m_n, std_n], axis=1)
    mean_5 = np.maximum(noise_crop, 0.0).mean(axis=(2, 3))
    mul_4 = np.log(hp_sq.mean(axis=(2, 3))) * float(inits["val_76"])
    cat_5 = np.concatenate([cat_4, gain_hint, mean_5, mul_4], axis=1)

    n_h = silu(cat_5 @ inits["global_net.noise_head.0.weight"].T + inits["global_net.noise_head.0.bias"])
    n_out = n_h @ inits["global_net.noise_head.2.weight"].T + inits["global_net.noise_head.2.bias"]
    n0 = np.clip(n_out[:, 0:1], float(inits["val_89"]), float(inits["val_91"]))
    n1 = np.clip(n_out[:, 1:2], float(inits["val_104"]), float(inits["val_106"]))
    noise_log_params = np.concatenate([n0, n1], axis=1)

    cat_7 = np.concatenate([cat_1, awb_log_gains], axis=1)
    t_h = silu(cat_7 @ inits["global_net.tone_head.0.weight"].T + inits["global_net.tone_head.0.bias"])
    t_out = t_h @ inits["global_net.tone_head.2.weight"].T + inits["global_net.tone_head.2.bias"]
    exposure_log2 = np.clip(t_out[:, 0:1], float(inits["val_119"]), float(inits["val_121"]))
    lut_w = t_out[:, 1:8]
    lut_res = np.einsum("bk,kcdhw->bcdhw", lut_w, inits["lut_renderer.basis_residuals"])
    lut_3d = np.clip(inits["lut_renderer.identity_lut"][None, ...] + lut_res,
                     float(inits["val_135"]), float(inits["val_137"]))

    return {
        "awb_log_gains": awb_log_gains,
        "noise_log_params": noise_log_params,
        "exposure_log2": exposure_log2,
        "lut_3d": lut_3d,
        "silu_8": silu_8,
        "silu_16": silu_16,
        "cat_scene": cat_scene,
        "cat_noise": cat_noise,
        "stats": stats,
    }


def make_synthetic_input(seed=42):
    rng = np.random.default_rng(seed)
    # Realistic linear RGGB preview (0.05..0.6) with slight warm tint + saturation mask
    yy, xx = np.meshgrid(np.linspace(0, 1, 256), np.linspace(0, 1, 256), indexing="ij")
    img = np.zeros((1, 8, 256, 256), dtype=np.float32)
    img[0, 0] = 0.28 + 0.15 * np.sin(3 * xx) + 0.05 * yy + rng.normal(0, 0.01, (256, 256))
    img[0, 1] = 0.22 + 0.12 * np.cos(2 * yy) + 0.04 * xx + rng.normal(0, 0.01, (256, 256))
    img[0, 2] = 0.22 + 0.12 * np.cos(2 * yy) + 0.04 * xx + rng.normal(0, 0.01, (256, 256))
    img[0, 3] = 0.14 + 0.08 * np.sin(4 * xx * yy) + rng.normal(0, 0.01, (256, 256))
    img[0, 0:4] = np.clip(img[0, 0:4], 0.01, 0.95)
    img[0, 4:8] = (img[0, 0:4] > 0.90).astype(np.float32)
    noise_crop = img[:, 0:4, 64:192, 64:192].copy()
    gain_hint = np.array([[np.log(2.0), np.log(400.0)]], dtype=np.float32)
    return img, noise_crop, gain_hint


if __name__ == "__main__":
    inits = load_onnx_weights()
    img, nc, gh = make_synthetic_input()
    out = run_global_isp_fp32(inits, img, nc, gh, record_stats=True)
    print("awb_log_gains:   ", out["awb_log_gains"])
    print("noise_log_params:", out["noise_log_params"])
    print("exposure_log2:   ", out["exposure_log2"])
    print("lut_3d shape/min/max/mean:", out["lut_3d"].shape,
          out["lut_3d"].min(), out["lut_3d"].max(), out["lut_3d"].mean())
    for k, s in out["stats"].items():
        if k.endswith("_silu") or k.endswith("_in"):
            print(f"  {k:12s} {str(s['shape']):18s} min={s['min']:7.3f} max={s['max']:7.3f} p999={s['p999']:6.3f}")
