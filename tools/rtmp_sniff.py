"""极简 RTMP 服务端：只做握手 + connect/createStream/publish 应答，
然后把收到的所有消息打印出来。用来诊断我们客户端发出去的字节是否符合规范。

用法: python rtmp_sniff.py <port> [wav 输出路径]
"""
import socket
import struct
import sys
import time

HOST = "127.0.0.1"


def read_exact(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("peer closed")
        buf += chunk
    return buf


# ---------- AMF0 ----------
def amf_str(s):
    b = s.encode("utf-8")
    return b"\x02" + struct.pack(">H", len(b)) + b


def amf_num(v):
    return b"\x00" + struct.pack(">d", v)


def amf_null():
    return b"\x05"


def amf_obj(pairs):
    out = b"\x03"
    for k, v in pairs:
        kb = k.encode("utf-8")
        out += struct.pack(">H", len(kb)) + kb + v
    out += b"\x00\x00\x09"
    return out


def amf_bool(v):
    return b"\x01" + (b"\x01" if v else b"\x00")


# ---------- 发送 ----------
OUT_CHUNK = 4096   # 我们（服务端）声明并使用的块大小


def send_msg(conn, csid, mtype, msid, payload, ts=0):
    """按 RTMP 分块规则发送：首块带 fmt0 头，超出块大小的部分用 fmt3 续块。
    早期版本这里直接把整条消息当一块发出去，消息超过 128 字节就会让严格解析的
    客户端错位（connect 的 _result 约 130 字节，正好踩线）。"""
    hdr = struct.pack(">B", csid & 0x3F)
    hdr += struct.pack(">I", ts)[1:] + struct.pack(">I", len(payload))[1:]
    hdr += struct.pack(">B", mtype) + struct.pack("<I", msid)

    out = bytearray(hdr)
    off = 0
    while off < len(payload):
        n = min(OUT_CHUNK, len(payload) - off)
        out += payload[off:off + n]
        off += n
        if off < len(payload):
            out.append(0xC0 | (csid & 0x3F))   # fmt3 续块头
    conn.sendall(bytes(out))


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 19351
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((HOST, port))
    srv.listen(1)
    print(f"[sniff] listening on {HOST}:{port}", flush=True)

    conn, addr = srv.accept()
    print(f"[sniff] connected {addr}", flush=True)

    c0c1 = read_exact(conn, 1 + 1536)
    print(f"[sniff] C0={c0c1[0]} C1 前16字节={c0c1[1:17].hex()}", flush=True)
    conn.sendall(b"\x03" + b"\x00" * 1536 + c0c1[1:])
    read_exact(conn, 1536)

    # 向客户端声明我们的块大小（否则默认 128，稍长的命令消息就得拆续块）
    send_msg(conn, 2, 1, 0, struct.pack(">I", OUT_CHUNK))

    # 分块重组状态
    streams = {}      # csid -> [in_progress_payload, total_len, ts, type, msid, remaining]
    chunk_size = 128
    msgs = 0
    videos = 0
    audios = 0
    last_video_ts = -1
    first_video_payload = None
    t0 = time.time()

    while True:
        try:
            b0 = read_exact(conn, 1)[0]
        except ConnectionError:
            print("[sniff] peer closed", flush=True)
            break

        fmt = b0 >> 6
        cs = b0 & 0x3F
        if cs == 0:
            cs = 64 + read_exact(conn, 1)[0]
        elif cs == 1:
            cs = 64 + read_exact(conn, 1)[0] + 256 * read_exact(conn, 1)[0]

        st = streams.setdefault(cs, {"buf": b"", "len": 0, "ts": 0, "type": 0, "msid": 0,
                                     "left": 0, "tsdelta": 0})
        if fmt == 0:
            h = read_exact(conn, 11)
            st["ts"] = int.from_bytes(h[0:3], "big")
            st["len"] = int.from_bytes(h[3:6], "big")
            st["type"] = h[6]
            st["msid"] = int.from_bytes(h[7:11], "little")
            st["buf"] = b""
        elif fmt == 1:
            h = read_exact(conn, 7)
            st["tsdelta"] = int.from_bytes(h[0:3], "big")
            st["ts"] = (st["ts"] + st["tsdelta"]) & 0xFFFFFFFF
            st["len"] = int.from_bytes(h[3:6], "big")
            st["type"] = h[6]
            st["buf"] = b""
        elif fmt == 2:
            h = read_exact(conn, 3)
            st["tsdelta"] = int.from_bytes(h[0:3], "big")
            st["ts"] = (st["ts"] + st["tsdelta"]) & 0xFFFFFFFF
            st["buf"] = b""
        # fmt 3 续块：沿用上次头

        need = min(chunk_size, st["len"] - len(st["buf"]))
        if need < 0:
            need = 0
        if need > 0:
            st["buf"] += read_exact(conn, need)

        if st["len"] and len(st["buf"]) >= st["len"]:
            payload = st["buf"]
            msgs += 1
            t = st["type"]
            if t == 20:
                # AMF0 命令
                try:
                    nlen = struct.unpack(">H", payload[1:3])[0]
                    name = payload[3:3 + nlen].decode()
                    # 命令名之后就是一个 AMF0 number 事务号：必须原样回显
                    # 字符串结束于 3+nlen；紧跟 0x00（number 类型）+ 8 字节，故从 +1 开始
                    txid = struct.unpack(">d", payload[4 + nlen:12 + nlen])[0]
                except Exception:
                    name = "?"
                    txid = 0
                print(f"[{time.time()-t0:6.2f}s] AMF0 命令: {name} (len={len(payload)})", flush=True)
                if name == "connect":
                    send_msg(conn, 2, 5, 0, struct.pack(">I", 2500000))          # Window Ack
                    send_msg(conn, 2, 6, 0, struct.pack(">IB", 2500000, 2))      # Peer BW
                    body = amf_str("_result") + amf_num(txid)
                    body += amf_obj([("fmsVer", amf_str("FMS/3,0,1,123")),
                                     ("capabilities", amf_num(31))])
                    body += amf_obj([("level", amf_str("status")),
                                     ("code", amf_str("NetConnection.Connect.Success")),
                                     ("description", amf_str("ok"))])
                    send_msg(conn, 3, 20, 0, body)
                elif name in ("releaseStream", "FCPublish", "FCUnpublish", "deleteStream"):
                    # FMS 发布序列里的前置命令：回一个 _result 即可（不校验内容）
                    body = amf_str("_result") + amf_num(txid) + amf_null() + amf_null()
                    send_msg(conn, 3, 20, 0, body)
                elif name == "createStream":
                    body = amf_str("_result") + amf_num(txid) + amf_null() + amf_num(1)
                    send_msg(conn, 3, 20, 0, body)
                elif name == "publish":
                    body = amf_str("onStatus") + amf_num(0) + amf_null()
                    body += amf_obj([("level", amf_str("status")),
                                     ("code", amf_str("NetStream.Publish.Start")),
                                     ("description", amf_str("started"))])
                    send_msg(conn, 5, 20, 1, body)
                    print("[sniff] >>> publish 已应答，开始接收媒体数据", flush=True)
            elif t == 9:
                videos += 1
                if first_video_payload is None:
                    first_video_payload = payload
                kind = payload[1] if len(payload) > 1 else -1
                k = "config" if kind == 0 else ("frame" if kind == 1 else "?")
                key = (payload[0] >> 4) == 1
                if videos <= 6 or key:
                    print(f"[{time.time()-t0:6.2f}s] 视频 #{videos} ts={st['ts']} len={len(payload)} "
                          f"{k} key={key} 前16字节={payload[:16].hex()}", flush=True)
                if st["ts"] < last_video_ts:
                    print(f"[sniff] !! 视频时间戳回退 {last_video_ts} -> {st['ts']}", flush=True)
                last_video_ts = st["ts"]
            elif t == 8:
                audios += 1
                if audios <= 3:
                    print(f"[{time.time()-t0:6.2f}s] 音频 #{audios} ts={st['ts']} len={len(payload)} "
                          f"头={payload[:4].hex()}", flush=True)
            elif t == 1:
                # Set Chunk Size：后面必须按新尺寸切块
                if len(payload) >= 4:
                    chunk_size = int.from_bytes(payload[:4], "big") & 0x7FFFFFFF
                    print(f"[sniff] 客户端 SetChunkSize={chunk_size}", flush=True)
            elif t in (5, 6):
                pass  # 控制消息
            else:
                print(f"[{time.time()-t0:6.2f}s] 其他消息 type={t} len={len(payload)}", flush=True)
            st["buf"] = b""



    print(f"[sniff] 合计 {msgs} 条消息，视频 {videos}，音频 {audios}", flush=True)
    if first_video_payload:
        print(f"[sniff] 首条视频负载: {first_video_payload[:32].hex()}", flush=True)
    conn.close()
    srv.close()


if __name__ == "__main__":
    main()
