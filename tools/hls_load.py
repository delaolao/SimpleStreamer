"""HLS 观看端负载模拟器（标准库，keep-alive）。

每个虚拟观众：
  1. 每 1 秒拉一次 media playlist（3 秒分片）
  2. 有新分片就下载（只追最新一个，模拟真实播放器）
  3. 统计请求数、错误数、字节数与延迟分位

用法: python hls_load.py <media playlist url> <viewers> <seconds>
"""
import http.client
import statistics
import sys
import threading
import time
from urllib.parse import urlsplit

url = sys.argv[1]
viewers = int(sys.argv[2])
seconds = int(sys.argv[3])

sp = urlsplit(url)
host, port = sp.hostname, sp.port or 80
path = sp.path
base_path = path.rsplit("/", 1)[0] + "/"

lock = threading.Lock()
stats = {"req": 0, "err": 0, "bytes": 0, "lat": [], "first_err": ""}
stop_at = time.time() + seconds


def fetch(conn, p):
    conn.request("GET", p, headers={"User-Agent": "hls-load/1.0"})
    r = conn.getresponse()
    data = r.read()
    if r.status != 200:
        raise RuntimeError(f"HTTP {r.status}")
    return data


def player():
    conn = None
    seen = set()
    primed = False
    while time.time() < stop_at:
        try:
            if conn is None:
                conn = http.client.HTTPConnection(host, port, timeout=8)
            t0 = time.time()
            body = fetch(conn, path).decode("utf-8", "ignore")
            lat = time.time() - t0
            names = [ln.strip() for ln in body.splitlines()
                     if ln and not ln.startswith("#")]
            newest = names[-1] if names else None
            with lock:
                stats["req"] += 1
                stats["lat"].append(lat)
            if newest and primed and newest not in seen:
                t1 = time.time()
                data = fetch(conn, base_path + newest)
                dt = time.time() - t1
                with lock:
                    stats["req"] += 1
                    stats["bytes"] += len(data)
                    stats["lat"].append(dt)
                seen.add(newest)
                if len(seen) > 200:
                    seen.clear()
            primed = True
        except Exception as e:  # noqa: BLE001
            with lock:
                stats["err"] += 1
                if not stats["first_err"]:
                    stats["first_err"] = f"{type(e).__name__}: {e}"
            try:
                if conn:
                    conn.close()
            except Exception:  # noqa: BLE001
                pass
            conn = None
        time.sleep(1.0)
    if conn:
        conn.close()


threads = [threading.Thread(target=player, daemon=True) for _ in range(viewers)]
start = time.time()
for t in threads:
    t.start()
for t in threads:
    t.join()
elapsed = time.time() - start

lat = sorted(stats["lat"])
p50 = statistics.median(lat) if lat else 0
p95 = lat[int(len(lat) * 0.95)] if lat else 0
mbps = stats["bytes"] * 8 / elapsed / 1e6

print(f"viewers={viewers} seconds={elapsed:.1f} requests={stats['req']} "
      f"errors={stats['err']} traffic={stats['bytes']/1e6:.1f}MB "
      f"rate={mbps:.0f}Mbps p50={p50*1000:.0f}ms p95={p95*1000:.0f}ms")
if stats["first_err"]:
    print("first_error:", stats["first_err"])
