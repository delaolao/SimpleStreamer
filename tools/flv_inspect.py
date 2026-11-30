"""FLV 结构检查器（L1 断言用，不依赖 ffmpeg）。

用法: python flv_inspect.py <file.flv> [--tags N]
退出码: 0 = 结构符合预期；1 = 不符合
"""
import sys
import struct


def u24(b, o):
    return (b[o] << 16) | (b[o + 1] << 8) | b[o + 2]


def u32(b, o):
    return struct.unpack(">I", b[o : o + 4])[0]


def avcc_counts(cfg):
    """解析 AVCDecoderConfigurationRecord，返回 (SPS 数, PPS 数)。"""
    if len(cfg) < 7:
        return 0, 0
    p = 5
    nsps = cfg[p] & 0x1F
    p += 1
    for _ in range(nsps):
        if p + 2 > len(cfg):
            return 0, 0
        n = (cfg[p] << 8) | cfg[p + 1]
        p += 2 + n
    if p >= len(cfg):
        return nsps, 0
    npps = cfg[p]
    p += 1
    for _ in range(npps):
        if p + 2 > len(cfg):
            break
        n = (cfg[p] << 8) | cfg[p + 1]
        p += 2 + n
    return nsps, npps


def nalu_types(payload):
    """AVCC: 4 字节长度前缀。返回 [(type, len)]"""
    out = []
    p = 0
    while p + 4 <= len(payload):
        n = u32(payload, p)
        p += 4
        if n == 0 or p + n > len(payload):
            break
        out.append((payload[p] & 0x1F, n))
        p += n
    return out


def main():
    path = sys.argv[1]
    show = int(sys.argv[sys.argv.index("--tags") + 1]) if "--tags" in sys.argv else 20
    data = open(path, "rb").read()
    problems = []

    if data[0:3] != b"FLV":
        print("FAIL: 不是 FLV")
        return 1
    version = data[3]
    flags = data[4]
    header_size = u32(data, 5)
    print(f"FLV version={version} flags=0x{flags:02X} headerSize={header_size} size={len(data)}")
    has_audio = bool(flags & 0x04)
    has_video = bool(flags & 0x01)
    print(f"  视频={has_video} 音频={has_audio}")

    p = header_size + 4
    tags = []
    while p + 11 <= len(data):
        ttype = data[p]
        dsize = u24(data, p + 1)
        ts = u24(data, p + 4) | (data[p + 7] << 24)
        body = data[p + 11 : p + 11 + dsize]
        prev = u32(data, p + 11 + dsize) if p + 11 + dsize + 4 <= len(data) else None
        tags.append((ttype, ts, dsize, body, prev))
        p += 11 + dsize + 4

    print(f"  标签总数 = {len(tags)}")
    for ttype, ts, dsize, body, prev in tags[:show]:
        name = {8: "AUDIO", 9: "VIDEO", 18: "SCRIPT"}.get(ttype, f"TYPE{ttype}")
        if prev is not None and prev != 11 + dsize:
            problems.append(f"tag#{len(problems)} PreviousTagSize 不一致")
        if ttype == 9 and body:
            b0 = body[0]
            frame_type = (b0 >> 4) & 0x0F
            codec = b0 & 0x0F
            ptype = body[1] if len(body) > 1 else -1
            cts = u24(body, 2) if len(body) > 4 else 0
            nalus = nalu_types(body[5:]) if ptype == 1 else []
            nalus_cfg = nalu_types(body[5:]) if ptype == 0 else []
            info = f"{name} ts={ts} size={dsize} frame={frame_type} codec={codec} avcPacketType={ptype} cts={cts}"
            if ptype == 1:
                info += f" nalus={[(t, n) for t, n in nalus]}"
            if ptype == 0:
                print(f"  {name} ts={ts} size={dsize} **AVC sequence header** {body[5:9].hex()}")
                continue
            print("  " + info)
        elif ttype == 8 and body:
            fmt = (body[0] >> 4) & 0x0F
            aac = body[1] if len(body) > 1 else -1
            kind = "AAC sequence header" if aac == 0 else "raw"
            print(f"  {name} ts={ts} size={dsize} fmt={fmt} aacPacketType={aac} ({kind})")
        else:
            print(f"  {name} ts={ts} size={dsize}")

    # ---- 断言 ----
    vtags = [t for t in tags if t[0] == 9]
    atags = [t for t in tags if t[0] == 8]
    script = [t for t in tags if t[0] == 18]

    if has_video:
        if not vtags:
            problems.append("声明有视频但没有视频 tag")
        else:
            first = vtags[0][3]
            if len(first) < 2 or first[1] != 0:
                problems.append("首个视频 tag 不是 AVC sequence header")
            else:
                nsps, npps = avcc_counts(first[5:])
                if nsps < 1:
                    problems.append("AVC sequence header 里没有 SPS")
                if npps < 1:
                    problems.append("AVC sequence header 里没有 PPS")
                print(f"  avcC: SPS={nsps} PPS={npps}")
            # 首个关键帧
            kf = [t for t in vtags if ((t[3][0] >> 4) & 0x0F) == 1]
            if not kf:
                problems.append("没有关键帧")
            # 时间戳单调
            ts = [t[1] for t in vtags]
            if any(ts[i + 1] < ts[i] for i in range(len(ts) - 1)):
                problems.append("视频时间戳不单调")
    if has_audio:
        if not atags:
            problems.append("声明有音频但没有音频 tag")
        else:
            if atags[0][3][1] != 0:
                problems.append("首个音频 tag 不是 AAC sequence header")
    if not script:
        problems.append("没有 onMetaData 脚本 tag")

    print()
    if problems:
        for x in problems:
            print("FAIL:", x)
        return 1
    # 只统计真正的音频帧：AAC sequence header（af 00）不算帧。
    # 之前只要求"存在音频 tag"，单独一个序列头就能 PASS，掩盖了"音频 0 帧"。
    real_audio = [t for t in atags if len(t[3]) > 1 and t[3][1] != 0]
    if atags and not real_audio:
        print(f"FAIL: 有音频序列头但没有任何音频帧（{len(atags)} 个 tag 全是 config）")
        return 1
    # 视频序列头必须排在音频配置与元数据之前（部分服务端在头部窗口内看不到 SPS/PPS 就放弃）
    order = []
    for i, t in enumerate(tags):
        if t[0] == 9 and len(t[3]) > 1 and t[3][1] == 0:
            order.append(("video_cfg", i))
        elif t[0] == 8 and len(t[3]) > 1 and t[3][1] == 0:
            order.append(("audio_cfg", i))
        elif t[0] == 18:
            order.append(("meta", i))
    if order:
        first = order[0][0]
        if first != "video_cfg":
            print(f"FAIL: 首个头部 tag 是 {first}，应为 video_cfg（顺序={[o[0] for o in order]}）")
            return 1
    print(f"PASS: 视频 {len(vtags)} 帧, 音频 {len(real_audio)} 帧, 脚本 {len(script)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
