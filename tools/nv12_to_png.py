"""把 --smoke 落盘的裸 NV12 帧转成 PNG，用于人眼校验合成结果。"""
import sys
import numpy as np
from PIL import Image


def nv12_to_rgb(buf: bytes, w: int, h: int) -> Image.Image:
    y = np.frombuffer(buf[: w * h], dtype=np.uint8).reshape(h, w).astype(np.float32)
    uv = np.frombuffer(buf[w * h : w * h * 3 // 2], dtype=np.uint8)
    u = uv[0::2].reshape(h // 2, w // 2).astype(np.float32) - 128.0
    v = uv[1::2].reshape(h // 2, w // 2).astype(np.float32) - 128.0
    u = np.repeat(np.repeat(u, 2, axis=0), 2, axis=1)
    v = np.repeat(np.repeat(v, 2, axis=0), 2, axis=1)
    # BT.709 limited range
    r = 1.164 * (y - 16) + 1.793 * v
    g = 1.164 * (y - 16) - 0.213 * u - 0.533 * v
    b = 1.164 * (y - 16) + 2.112 * u
    rgb = np.stack([r, g, b], axis=-1)
    return Image.fromarray(np.clip(rgb, 0, 255).astype(np.uint8))


def main() -> int:
    path = sys.argv[1]
    w, h = int(sys.argv[2]), int(sys.argv[3])
    frames = [int(x) for x in sys.argv[4].split(",")]
    out_prefix = sys.argv[5]
    fsz = w * h * 3 // 2
    with open(path, "rb") as f:
        for idx in frames:
            f.seek(idx * fsz)
            data = f.read(fsz)
            if len(data) < fsz:
                print(f"frame {idx}: 数据不足")
                continue
            img = nv12_to_rgb(data, w, h)
            out = f"{out_prefix}_f{idx:04d}.png"
            img.save(out)
            arr = np.asarray(img).astype(np.float32)
            print(f"{out}  mean={arr.mean():.1f} std={arr.std():.1f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
