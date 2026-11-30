// RTMP 发布客户端：握手 + AMF0 + Chunk 流 + connect/createStream/publish + 保活
#include "ss/istreamer.h"
#include "ss/log.h"
#include "ss/url.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace ss {

namespace {

constexpr u32 kOutChunkSize = 4096;
constexpr u32 kWindowAckSize = 2500000;

// AMF0 命令事务号。每个命令必须用不同的事务号，否则无法把 _result 对应回是哪条命令
// （历史上 connect 与 createStream 都写死 1，靠响应先后顺序蒙对）。
constexpr double kTxConnect = 1;
constexpr double kTxReleaseStream = 2;
constexpr double kTxFcPublish = 3;
constexpr double kTxCreateStream = 4;
constexpr double kTxPublish = 5;

// ---------------- Socket ----------------
class TcpTransport {
public:
    ~TcpTransport() { Close(); }

    bool Connect(const std::string& host, int port, u32 timeoutMs) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* res = nullptr;
        char portStr[16];
        std::snprintf(portStr, sizeof(portStr), "%d", port);
        if (::getaddrinfo(host.c_str(), portStr, &hints, &res) != 0 || !res) {
            m_lastError = 10060;
            return false;
        }
        bool ok = false;
        for (addrinfo* ai = res; ai && !ok; ai = ai->ai_next) {
            SOCKET s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            u_long nb = 1;
            ::ioctlsocket(s, FIONBIO, &nb);
            int rc = ::connect(s, ai->ai_addr, (int)ai->ai_addrlen);
            if (rc == SOCKET_ERROR) {
                const int err = ::WSAGetLastError();
                if (err == WSAEWOULDBLOCK) {
                    fd_set wf, ef;
                    FD_ZERO(&wf);
                    FD_ZERO(&ef);
                    FD_SET(s, &wf);
                    FD_SET(s, &ef);
                    timeval tv{};
                    tv.tv_sec = timeoutMs / 1000;
                    tv.tv_usec = (timeoutMs % 1000) * 1000;
                    const int sel = ::select(0, nullptr, &wf, &ef, &tv);
                    if (sel > 0 && FD_ISSET(s, &wf)) {
                        int soErr = 0;
                        int len = sizeof(soErr);
                        ::getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soErr, &len);
                        if (soErr == 0) {
                            ok = true;
                        } else {
                            m_lastError = soErr;
                        }
                    } else {
                        m_lastError = (sel == 0) ? WSAETIMEDOUT : ::WSAGetLastError();
                    }
                } else {
                    m_lastError = err;
                }
            } else {
                ok = true;
            }
            if (!ok) {
                ::closesocket(s);
                continue;
            }
            // 复位为阻塞 + 收发超时
            nb = 0;
            ::ioctlsocket(s, FIONBIO, &nb);
            DWORD tmo = 10000;
            ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
            ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof(tmo));
            int one = 1;
            ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
            m_sock = s;
        }
        ::freeaddrinfo(res);
        return ok;
    }

    bool Send(const void* data, size_t n) {
        const char* p = (const char*)data;
        size_t sent = 0;
        while (sent < n) {
            int rc = ::send(m_sock, p + sent, (int)(n - sent), 0);
            if (rc <= 0) {
                m_lastError = ::WSAGetLastError();
                return false;
            }
            sent += (size_t)rc;
        }
        return true;
    }

    // 零成本判断是否有数据待读（ioctlsocket 不进定时器，select 会）
    bool DataAvailable() {
        u_long avail = 0;
        if (::ioctlsocket(m_sock, FIONREAD, &avail) != 0) return false;
        return avail > 0;
    }

    bool WaitReadable(u32 ms) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(m_sock, &rf);
        timeval tv{};
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        const int rc = ::select(0, &rf, nullptr, nullptr, &tv);
        return rc > 0;
    }

    // 带超时的读；>0 字节数，0 = 对端关闭，-1 = 超时/错误
    int RecvTimeout(void* buf, int n, u32 timeoutMs) {
        if (!WaitReadable(timeoutMs)) {
            m_lastError = WSAETIMEDOUT;
            return -1;
        }
        int rc = ::recv(m_sock, (char*)buf, n, 0);
        if (rc > 0) m_received += (u64)rc;
        else if (rc == 0) m_peerClosed = true;
        else m_lastError = ::WSAGetLastError();
        return rc;
    }

    u64 TotalReceived() const { return m_totalReceived; }

    bool RecvFullTimeout(void* buf, size_t n, u32 timeoutMs) {
        char* p = (char*)buf;
        size_t got = 0;
        const u64 deadline = ::GetTickCount64() + timeoutMs;
        while (got < n) {
            const u64 now = ::GetTickCount64();
            if (now >= deadline) return false;
            int rc = RecvTimeout(p + got, (int)(n - got), (u32)(deadline - now));
            if (rc <= 0) return false;
            got += (size_t)rc;
            m_totalReceived += (u64)rc;
        }
        return true;
    }

    // 优雅关闭：先 shutdown(SD_SEND) 发 FIN，再把对端剩余数据读干净。
    // 直接 shutdown(SD_BOTH)+closesocket 会在有未读数据时产生 RST，
    // 对端 RTMP 解析器可能读到半截 chunk（Owncast/joy5 已知会因此崩溃）。
    void Close() {
        if (m_sock == INVALID_SOCKET) return;
        ::shutdown(m_sock, SD_SEND);
        char buf[512];
        const u64 deadline = ::GetTickCount64() + 800;
        while (::GetTickCount64() < deadline) {
            if (!WaitReadable(150)) break;
            const int rc = ::recv(m_sock, buf, sizeof(buf), 0);
            if (rc <= 0) break;
        }
        ::closesocket(m_sock);
        m_sock = INVALID_SOCKET;
    }

    int LastError() const { return m_lastError; }
    bool PeerClosed() const { return m_peerClosed; }
    u64 Received() const { return m_received; }

private:
    SOCKET m_sock = INVALID_SOCKET;
    u64 m_totalReceived = 0;   // 累计收到字节（Acknowledgement 用）
    int m_lastError = 0;
    u64 m_received = 0;
    bool m_peerClosed = false;
};

// ---------------- AMF0 ----------------
struct AmfValue {
    enum Kind { Null, Number, Boolean, String, Object, EcmaArray, Undefined } kind = Null;
    double num = 0;
    bool b = false;
    std::string str;
    std::map<std::string, AmfValue> obj;

    const AmfValue* Find(const std::string& k) const {
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    std::string GetString(const std::string& k, const std::string& def = "") const {
        const AmfValue* v = Find(k);
        return (v && v->kind == String) ? v->str : def;
    }
};

bool Amf0Decode(const u8* p, size_t n, size_t& off, AmfValue& out, int depth) {
    if (depth > 8 || off >= n) return false;
    const u8 type = p[off++];
    switch (type) {
        case 0x00: {  // number
            if (off + 8 > n) return false;
            u8 tmp[8];
            for (int i = 0; i < 8; ++i) tmp[i] = p[off + 7 - i];
            std::memcpy(&out.num, tmp, 8);
            out.kind = AmfValue::Number;
            off += 8;
            return true;
        }
        case 0x01: {
            if (off + 1 > n) return false;
            out.b = p[off++] != 0;
            out.kind = AmfValue::Boolean;
            return true;
        }
        case 0x02: {  // string
            if (off + 2 > n) return false;
            const u16 len = (u16)((p[off] << 8) | p[off + 1]);
            off += 2;
            if (off + len > n) return false;
            out.str.assign((const char*)p + off, len);
            out.kind = AmfValue::String;
            off += len;
            return true;
        }
        case 0x03:    // object
        case 0x08: {  // ECMA array
            if (type == 0x08) {
                if (off + 4 > n) return false;
                off += 4;   // count 不可信，按 end marker 解析
            }
            out.kind = (type == 0x03) ? AmfValue::Object : AmfValue::EcmaArray;
            for (;;) {
                if (off + 2 > n) return false;
                const u16 klen = (u16)((p[off] << 8) | p[off + 1]);
                off += 2;
                if (klen == 0) {
                    if (off >= n) return false;
                    const u8 marker = p[off++];
                    return marker == 0x09;
                }
                if (off + klen > n) return false;
                std::string key((const char*)p + off, klen);
                off += klen;
                AmfValue v;
                if (!Amf0Decode(p, n, off, v, depth + 1)) return false;
                out.obj[key] = std::move(v);
            }
        }
        case 0x05:
            out.kind = AmfValue::Null;
            return true;
        case 0x06:
            out.kind = AmfValue::Undefined;
            return true;
        case 0x0A: {  // strict array
            if (off + 4 > n) return false;
            const u32 cnt = ((u32)p[off] << 24) | ((u32)p[off + 1] << 16) |
                            ((u32)p[off + 2] << 8) | p[off + 3];
            off += 4;
            out.kind = AmfValue::EcmaArray;
            for (u32 i = 0; i < cnt; ++i) {
                AmfValue v;
                if (!Amf0Decode(p, n, off, v, depth + 1)) return false;
                out.obj[std::to_string(i)] = std::move(v);
            }
            return true;
        }
        default:
            return false;
    }
}

void AmfPutU16(std::vector<u8>& v, u16 x) {
    v.push_back((u8)(x >> 8));
    v.push_back((u8)x);
}
void AmfPutU32(std::vector<u8>& v, u32 x) {
    v.push_back((u8)(x >> 24));
    v.push_back((u8)(x >> 16));
    v.push_back((u8)(x >> 8));
    v.push_back((u8)x);
}
void AmfPutString(std::vector<u8>& v, const std::string& s) {
    v.push_back(0x02);
    AmfPutU16(v, (u16)s.size());
    v.insert(v.end(), s.begin(), s.end());
}
void AmfPutNumber(std::vector<u8>& v, double d) {
    v.push_back(0x00);
    u8 tmp[8];
    std::memcpy(tmp, &d, 8);
    for (int i = 7; i >= 0; --i) v.push_back(tmp[i]);
}
void AmfPutBool(std::vector<u8>& v, bool b) {
    v.push_back(0x01);
    v.push_back(b ? 1 : 0);
}
void AmfPutNull(std::vector<u8>& v) { v.push_back(0x05); }
void AmfPutKey(std::vector<u8>& v, const char* k) {
    const u16 n = (u16)std::strlen(k);
    AmfPutU16(v, n);
    v.insert(v.end(), k, k + n);
}
void AmfPutObjectBegin(std::vector<u8>& v) { v.push_back(0x03); }
void AmfPutObjectEnd(std::vector<u8>& v) {
    v.push_back(0);
    v.push_back(0);
    v.push_back(0x09);
}

// ---------------- 客户端 ----------------
class RtmpStreamer final : public IStreamer {
public:
    ~RtmpStreamer() override { Close(); }

    void SetErrorSink(StreamErrorSink sink) override { m_sink = std::move(sink); }

    StreamState State() const override { return m_state; }

    HRESULT Connect(const std::string& url, const std::string& key, u32 timeoutMs) override {
        Close();
        m_state = StreamState::Connecting;

        RtmpTarget t = ParseRtmpTarget(url, key);
        if (!t.ok) {
            Report(ErrCode::E301, L"推流地址无效: " + U2W(t.error));
            m_state = StreamState::Failed;
            return E_INVALIDARG;
        }
        m_target = t;
        m_app = t.app;
        m_streamName = t.streamName;

        if (t.scheme == "rtmps") {
            Report(ErrCode::E303, L"rtmps 需要 TLS：当前构建尚未接入 SChannel（见 M3 报告）");
            m_state = StreamState::Failed;
            return E_NOTIMPL;
        }

        if (!m_wsa) {
            WSADATA wsa{};
            ::WSAStartup(MAKEWORD(2, 2), &wsa);
            m_wsa = true;
        }

        if (!m_transport.Connect(t.hostLower, t.port, timeoutMs)) {
            const int err = m_transport.LastError();
            Report(MapSocketError(err), L"连接 " + U2W(t.hostLower) + L":" +
                                            std::to_wstring(t.port) + L" 失败");
            m_state = StreamState::Failed;
            return E_FAIL;
        }

        if (!Handshake()) {
            Report(ErrCode::E301, L"RTMP 握手失败");
            m_state = StreamState::Failed;
            return E_FAIL;
        }

        // SetChunkSize + WindowAckSize
        std::vector<u8> cs;
        AmfPutU32(cs, kOutChunkSize);
        SendMessage(2, 1, 0, 0, cs.data(), cs.size());
        std::vector<u8> wa;
        AmfPutU32(wa, kWindowAckSize);
        SendMessage(2, 5, 0, 0, wa.data(), wa.size());
        m_outChunkSize = kOutChunkSize;

        if (!SendConnect(timeoutMs)) {
            m_state = StreamState::Failed;
            return E_FAIL;
        }
        return S_OK;
    }

    HRESULT Publish(const std::string& streamName) override {
        if (m_state != StreamState::Connecting) return E_FAIL;
        m_streamName = streamName.empty() ? m_target.streamName : streamName;

        // FMS 发布序列的前两步（方案 §4.7 一直这么写，但代码此前漏实现）：
        // SRS / nginx-rtmp / MediaMTX 会忽略它们，Twitch 这类 FMS 系接入端要求先登记，
        // 缺了会出现「connect 成功、createStream 成功，但 publish 永远等不到 Publish.Start」。
        // 这两条按规范不回 _result，发完不等，直接进入 createStream。
        if (!SendFmsPrePublish()) {
            m_state = StreamState::Failed;
            return E_FAIL;
        }
        if (!CreateStream()) {
            m_state = StreamState::Failed;
            return E_FAIL;
        }
        return DoPublish();
    }

    HRESULT Send(const std::vector<u8>& flvTag) override {
        if (m_state != StreamState::Publishing) return E_FAIL;
        if (flvTag.size() < 15) return E_INVALIDARG;
        const u8 type = flvTag[0];
        const u32 size = ((u32)flvTag[1] << 16) | ((u32)flvTag[2] << 8) | flvTag[3];
        const u32 ts = ((u32)flvTag[4] << 16) | ((u32)flvTag[5] << 8) | flvTag[6] |
                       ((u32)flvTag[7] << 24);
        if (size + 15 > flvTag.size()) return E_INVALIDARG;
        const u8* body = flvTag.data() + 11;

        // 控制消息前先处理服务器发来的数据（Ping/Ack 等）
        PumpIncoming(0);
        if (m_state != StreamState::Publishing) return E_FAIL;

        const u8 msgType = (type == 9) ? 9 : (type == 8) ? 8 : 18;
        const u8 csid = (type == 9) ? 6 : (type == 8) ? 7 : 5;
        const u32 sid = (msgType == 18) ? m_streamId : m_streamId;
        if (!SendMessage(csid, msgType, sid, ts, body, size)) {
            Report(ErrCode::E302, L"发送失败");
            m_state = StreamState::Failed;
            return E_FAIL;
        }
        return S_OK;
    }

    void Close() override {
        if (m_state == StreamState::Publishing) {
            // FCUnpublish + deleteStream，失败也无所谓
            std::vector<u8> v;
            AmfPutString(v, "FCUnpublish");
            AmfPutNumber(v, 0);
            AmfPutNull(v);
            AmfPutString(v, m_streamName);
            SendMessage(3, 20, 0, 0, v.data(), v.size());
            std::vector<u8> d;
            AmfPutString(d, "deleteStream");
            AmfPutNumber(d, 0);
            AmfPutNull(d);
            AmfPutNumber(d, (double)m_streamId);
            SendMessage(3, 20, 0, 0, d.data(), d.size());
            ::Sleep(80);   // 让服务端来得及处理 unpublish，再发 FIN
        }
        m_transport.Close();
        if (m_state != StreamState::Failed) m_state = StreamState::Idle;
    }

private:
    void Report(ErrCode c, const std::wstring& detail) {
        SS_LOG_ERROR("%s %s", W2U(ErrName(c)).c_str(), W2U(detail).c_str());
        if (m_sink) m_sink(c, detail);
    }

    // ---- 握手 ----
    bool Handshake() {
        u8 c0c1[1 + 1536];
        c0c1[0] = 3;
        std::memset(c0c1 + 1, 0, 1536);
        // time 0 / zero / random
        for (int i = 8; i < 1536; ++i) c0c1[1 + i] = (u8)(i * 7 + 11);
        if (!m_transport.Send(c0c1, sizeof(c0c1))) return false;

        u8 s0s1s2[1 + 1536 + 1536];
        if (!m_transport.RecvFullTimeout(s0s1s2, sizeof(s0s1s2), 8000)) return false;
        if (s0s1s2[0] != 3) {
            SS_LOG_ERROR("rtmp: 服务器版本 %u != 3", (unsigned)s0s1s2[0]);
            return false;
        }
        // C2 = 回显 S1
        if (!m_transport.Send(s0s1s2 + 1, 1536)) return false;
        return true;
    }

    // ---- 消息发送 ----
    bool SendMessage(u8 csid, u8 type, u32 streamId, u32 ts, const u8* body, size_t len) {
        std::vector<u8> hdr;
        hdr.push_back((u8)(csid & 0x3F));   // fmt 0
        hdr.push_back((u8)(ts >> 16));
        hdr.push_back((u8)(ts >> 8));
        hdr.push_back((u8)ts);
        hdr.push_back((u8)(len >> 16));
        hdr.push_back((u8)(len >> 8));
        hdr.push_back((u8)len);
        hdr.push_back(type);
        // message stream id 小端
        hdr.push_back((u8)streamId);
        hdr.push_back((u8)(streamId >> 8));
        hdr.push_back((u8)(streamId >> 16));
        hdr.push_back((u8)(streamId >> 24));
        if (ts >= 0xFFFFFF) {
            hdr.push_back((u8)(ts >> 24));
            hdr.push_back(0);
            hdr.push_back(0);
            hdr.push_back(0);
        }

        std::vector<u8> out;
        out.reserve(hdr.size() + len + (len / m_outChunkSize + 1));
        out.insert(out.end(), hdr.begin(), hdr.end());

        size_t off = 0;
        while (off < len) {
            const size_t n = std::min<size_t>(m_outChunkSize, len - off);
            out.insert(out.end(), body + off, body + off + n);
            off += n;
            if (off < len) out.push_back((u8)(0xC0 | (csid & 0x3F)));   // fmt 3 续块
        }
        if (!m_transport.Send(out.data(), out.size())) {
            SS_LOG_ERROR("rtmp: send 失败 type=%u len=%zu wsa=%d peerClosed=%d", (unsigned)type,
                         len, m_transport.LastError(), m_transport.PeerClosed() ? 1 : 0);
            return false;
        }
        return true;
    }

    // ---- 读消息 ----
    bool ReadMessage(u8& type, u32& streamId, u32& ts, std::vector<u8>& payload, int timeoutMs) {
        const u64 deadline = GetTickCount64() + (timeoutMs > 0 ? timeoutMs : 10000);
        for (;;) {
            if (m_chunkPending) {
                // 有未完成消息，直接继续
            } else if (GetTickCount64() > deadline) {
                return false;
            }

            u8 b0 = 0;
            const u64 now = ::GetTickCount64();
            if (now >= deadline) return false;
            if (!m_transport.RecvFullTimeout(&b0, 1, (u32)(deadline - now))) return false;
            const u8 fmt = b0 >> 6;
            u32 csid = b0 & 0x3F;
            if (csid == 0) {
                u8 x = 0;
                if (!m_transport.RecvFullTimeout(&x, 1, 2000)) return false;
                csid = 64 + x;
            } else if (csid == 1) {
                u8 x[2];
                if (!m_transport.RecvFullTimeout(x, 2, 2000)) return false;
                csid = 64 + x[0] + (u32)x[1] * 256;
            }

            ChunkState& st = m_states[csid];
            u8 hdr[11];
            if (fmt <= 2) {
                const int need = (fmt == 0) ? 11 : (fmt == 1) ? 7 : 3;
                if (!m_transport.RecvFullTimeout(hdr, need, 2000)) return false;
                u32 t = ((u32)hdr[0] << 16) | ((u32)hdr[1] << 8) | hdr[2];
                if (fmt <= 1) {
                    st.len = ((u32)hdr[3] << 16) | ((u32)hdr[4] << 8) | hdr[5];
                    st.type = hdr[6];
                }
                // 规范：0xFFFFFF 表示时间戳溢出，紧跟 4 字节扩展时间戳。
                // 格式 0/1/2 都可能出现；格式 3 在前一块带扩展时间戳时也要重复这 4 字节。
                const bool ext = (t == 0xFFFFFF);
                u32 extVal = 0;
                if (ext) {
                    u8 e[4] = {};
                    if (!m_transport.RecvFullTimeout(e, 4, 2000)) return false;
                    extVal = ((u32)e[0] << 24) | ((u32)e[1] << 16) | ((u32)e[2] << 8) | e[3];
                }
                if (fmt == 0) {
                    // 11 字节消息头：ts(3) len(3) type(1) streamId(4 小端) = hdr[7..10]。
                    st.sid = (u32)hdr[7] | ((u32)hdr[8] << 8) | ((u32)hdr[9] << 16) |
                             ((u32)hdr[10] << 24);
                    st.ts = ext ? extVal : t;
                    st.delta = st.ts;
                    st.hasExtTs = ext;
                } else if (fmt == 1) {
                    st.delta = ext ? extVal : t;   // 增量时间戳
                    st.ts += st.delta;
                    st.hasExtTs = ext;
                } else {
                    // 规范：格式 2 携带的是"增量"，与格式 1 一致（不是绝对时间戳）
                    st.delta = ext ? extVal : t;
                    st.ts += st.delta;
                    st.hasExtTs = ext;

                }
            } else {
                // fmt 3：前一块带扩展时间戳时，这一块头里也会重复那 4 字节，
                // 必须消费掉，否则会被当成 payload，导致解析失步。
                if (st.hasExtTs) {
                    u8 e[4] = {};
                    if (!m_transport.RecvFullTimeout(e, 4, 2000)) return false;
                }
                if (!st.active) st.ts += st.delta;
            }

            if (!st.active) {
                st.active = true;
                st.got = 0;
                st.buf.assign(st.len, 0);
            }
            const u32 want = std::min<u32>(m_inChunkSize, st.len - st.got);
            if (want > 0 && !m_transport.RecvFullTimeout(st.buf.data() + st.got, want, 2000))
                return false;
            st.got += want;

            if (st.got < st.len) continue;

            st.active = false;
            type = st.type;
            streamId = st.sid;
            ts = st.ts;
            payload.swap(st.buf);

            // 按服务器窗口回 Acknowledgement：规范要求，不回时部分服务器会限流或断开
            if (m_peerWindow > 0) {
                const u64 got = m_transport.TotalReceived();
                if (got - m_ackedBytes >= m_peerWindow) {
                    u8 ack[4] = {(u8)(got >> 24), (u8)(got >> 16), (u8)(got >> 8), (u8)got};
                    SendMessage(2, 3, 0, 0, ack, sizeof(ack));
                    m_ackedBytes = got;
                }
            }
            st.buf.clear();

            // 控制消息就地处理
            if (type == 1 && payload.size() >= 4) {
                const u32 ns = ((u32)payload[0] << 24) | ((u32)payload[1] << 16) |
                               ((u32)payload[2] << 8) | payload[3];
                // 注意：只改"接收"方向。发送方向必须保持我们自己声明的 4096，
                // 否则对端仍按 4096 解析，从第一个大消息起就会分块错位。
                // 规范要求 >0；个别实现会发 0，会让后续消息永远组装不出来
                const u32 cs = ns & 0x7FFFFFFF;
                if (cs >= 128 && cs <= 0x1000000) m_inChunkSize = cs;
                else SS_LOG_WARN("rtmp: 忽略非法 SetChunkSize=%u", ns);
                SS_LOG_INFO("rtmp: 服务器 SetChunkSize=%u（仅影响接收）", m_inChunkSize);
                return ReadMessage(type, streamId, ts, payload, timeoutMs);
            }
            if (type == 4 && payload.size() >= 6) {
                const u16 ev = (u16)((payload[0] << 8) | payload[1]);
                if (ev == 6) {   // PingRequest -> PingResponse
                    std::vector<u8> pong(payload.begin(), payload.begin() + 6);
                    pong[0] = 0;
                    pong[1] = 7;
                    SendMessage(2, 4, 0, 0, pong.data(), pong.size());
                } else if (ev == 0) {
                    SS_LOG_INFO("rtmp: StreamBegin");
                }
                return ReadMessage(type, streamId, ts, payload, timeoutMs);
            }
            if (type == 5 && payload.size() >= 4) {
                m_peerWindow = ((u32)payload[0] << 24) | ((u32)payload[1] << 16) |
                               ((u32)payload[2] << 8) | payload[3];
                SS_LOG_INFO("rtmp: 服务器 WindowAckSize=%u", m_peerWindow);
            }
            if (type == 3 && payload.size() >= 4) {
                // 服务器发来的 Acknowledgement，正常，忽略
                return ReadMessage(type, streamId, ts, payload, timeoutMs);

            }
            return true;
        }
    }

    struct ChunkState {
        u32 ts = 0, delta = 0, len = 0, sid = 0, got = 0;
        u8 type = 0;
        bool active = false;
        bool hasExtTs = false;
        std::vector<u8> buf;
    };

    // 处理已经到达的入站数据（不阻塞）
    void PumpIncoming(int timeoutMs) {
        u8 type = 0;
        u32 sid = 0, ts = 0;
        std::vector<u8> payload;
        // timeoutMs=0 时先用 FIONREAD 判断有没有数据：没数据就立刻返回。
        // 不能直接 select(0)——既慢（Windows 定时器粒度 15.6ms）又不能在半包上重试。
        if (timeoutMs == 0 && !m_transport.DataAvailable()) return;
        if (!ReadMessage(type, sid, ts, payload, timeoutMs > 0 ? timeoutMs : 1)) return;
        Dispatch(type, payload);
    }

    void Dispatch(u8 type, const std::vector<u8>& payload) {
        if (type != 20 || payload.size() < 3) return;
        size_t off = 0;
        AmfValue name;
        if (!Amf0Decode(payload.data(), payload.size(), off, name, 0)) return;
        if (name.kind != AmfValue::String) return;

        if (name.str == "_result") {
            AmfValue tx, arg;
            if (!Amf0Decode(payload.data(), payload.size(), off, tx, 0)) return;
            // createStream 的标准响应有 4 个顶层值：_result / txn / null(命令对象) / streamId。
            // 以前只解 3 个，第 3 个拿到的是 null，流 ID 永远读不到，只能靠下面那句
            // "失败则默认 1" 侥幸工作——遇到分配非 1 的服务器，publish 就会发到错误的流上，
            // 表现为「connect 成功但永远收不到 Publish.Start」。
            if (tx.kind != AmfValue::Number || (int)tx.num != (int)kTxCreateStream) {
                // releaseStream / FCPublish 的 _result（txn 2/3）属于正常应答，不刷屏
                if (tx.kind == AmfValue::Number) {
                    const int n = (int)tx.num;
                    if (n != (int)kTxReleaseStream && n != (int)kTxFcPublish)
                        SS_LOG_WARN("rtmp: 收到未知事务的 _result txn=%d", n);
                }
                return;
            }
            for (int i = 0; i < 4 && off < payload.size(); ++i) {
                if (!Amf0Decode(payload.data(), payload.size(), off, arg, 0)) break;
                if (arg.kind == AmfValue::Number) {
                    m_streamId = (u32)arg.num;
                    SS_LOG_INFO("rtmp: createStream -> id=%u", m_streamId);
                    return;
                }
            }
            SS_LOG_WARN("rtmp: createStream 的 _result 里没找到 stream id，按 1 处理");
            return;
        }
        if (name.str == "onStatus") {
            AmfValue tx, nul, info;
            Amf0Decode(payload.data(), payload.size(), off, tx, 0);
            Amf0Decode(payload.data(), payload.size(), off, nul, 0);
            if (!Amf0Decode(payload.data(), payload.size(), off, info, 0)) return;
            const std::string code = info.GetString("code");
            const std::string desc = info.GetString("description");
            SS_LOG_INFO("rtmp: onStatus code=%s desc=%s", code.c_str(), desc.c_str());
            // 记住最后一条 onStatus：publish 超时时用它区分「服务器明确拒绝」和「压根没回应」
            m_lastStatusCode = code;
            m_lastStatusDesc = desc;
            if (code == "NetStream.Publish.Start") {
                m_published = true;
            } else if (code == "NetStream.Publish.BadName" || code == "NetStream.Publish.Failed" ||
                       code == "NetConnection.Connect.Rejected") {
                Report(MapPublishStatus(code.c_str()), L"推流被拒绝: " + U2W(desc));
                m_state = StreamState::Failed;
            }
            return;
        }
        if (name.str == "_error") {
            Report(ErrCode::E301, L"服务器返回 _error");
            m_state = StreamState::Failed;
        }
    }

    bool SendConnect(u32 timeoutMs) {
        std::vector<u8> v;
        AmfPutString(v, "connect");
        AmfPutNumber(v, kTxConnect);
        AmfPutObjectBegin(v);
        AmfPutKey(v, "app");
        AmfPutString(v, m_app);
        AmfPutKey(v, "type");
        AmfPutString(v, "nonprivate");
        AmfPutKey(v, "flashVer");
        AmfPutString(v, "FMLE/3.0 (compatible; FMSc/1.0)");
        AmfPutKey(v, "tcUrl");
        AmfPutString(v, std::string("rtmp://") + m_target.host + ":" +
                            std::to_string(m_target.port) + "/" + m_app);
        AmfPutKey(v, "fpad");
        AmfPutBool(v, false);
        AmfPutKey(v, "capabilities");
        AmfPutNumber(v, 15);
        AmfPutKey(v, "audioCodecs");
        AmfPutNumber(v, 4071);
        AmfPutKey(v, "videoCodecs");
        AmfPutNumber(v, 252);
        AmfPutKey(v, "videoFunction");
        AmfPutNumber(v, 1);
        AmfPutKey(v, "objectEncoding");
        AmfPutNumber(v, 0);
        AmfPutObjectEnd(v);
        if (!SendMessage(3, 20, 0, 0, v.data(), v.size())) return false;

        // 等 _result
        const u64 deadline = GetTickCount64() + timeoutMs;
        while (GetTickCount64() < deadline) {
            u8 type = 0;
            u32 sid = 0, ts = 0;
            std::vector<u8> payload;
            const u64 left = deadline - GetTickCount64();
            if (!ReadMessage(type, sid, ts, payload, (int)left)) break;
            if (type == 20 && payload.size() > 3) {
                size_t off = 0;
                AmfValue name;
                if (Amf0Decode(payload.data(), payload.size(), off, name, 0) &&
                    name.kind == AmfValue::String && name.str == "_result") {
                    SS_LOG_INFO("rtmp: connect 成功");
                    return true;
                }
            }
        }
        Report(ErrCode::E300, L"connect 未收到 _result");
        return false;
    }

    // releaseStream / FCPublish：Flash Media Encoder 发布序列的前两步。
    // 这两条不回 _result，所以只发不等；chunk stream 3、message stream 0，与 connect 一致。
    bool SendFmsPrePublish() {
        auto send = [&](const char* cmd, double tx) {
            std::vector<u8> v;
            AmfPutString(v, cmd);
            AmfPutNumber(v, tx);
            AmfPutNull(v);
            AmfPutString(v, m_streamName);
            return SendMessage(3, 20, 0, 0, v.data(), v.size());
        };
        if (!send("releaseStream", kTxReleaseStream)) return false;
        if (!send("FCPublish", kTxFcPublish)) return false;
        SS_LOG_INFO("rtmp: 已发送 releaseStream / FCPublish（FMS 发布序列）");
        return true;
    }

    bool CreateStream() {
        std::vector<u8> v;
        AmfPutString(v, "createStream");
        AmfPutNumber(v, kTxCreateStream);
        AmfPutNull(v);
        if (!SendMessage(3, 20, 0, 0, v.data(), v.size())) return false;
        const u64 deadline = GetTickCount64() + 5000;
        while (GetTickCount64() < deadline && m_streamId == 0) {
            u8 type = 0;
            u32 sid = 0, ts = 0;
            std::vector<u8> payload;
            if (!ReadMessage(type, sid, ts, payload, 200)) continue;
            Dispatch(type, payload);
        }
        if (m_streamId == 0) m_streamId = 1;   // 多数服务器就用 1
        return true;
    }

    bool DoPublish() {
        std::vector<u8> v;
        AmfPutString(v, "publish");
        AmfPutNumber(v, kTxPublish);
        AmfPutNull(v);
        AmfPutString(v, m_streamName);
        AmfPutString(v, "live");
        SS_LOG_INFO("rtmp: 发送 publish stream=%s streamId=%u", m_streamName.c_str(),
                    m_streamId);
        if (!SendMessage(8, 20, m_streamId, 0, v.data(), v.size())) return false;

        m_state = StreamState::Publishing;
        const u64 deadline = GetTickCount64() + 5000;
        while (GetTickCount64() < deadline) {
            u8 type = 0;
            u32 sid = 0, ts = 0;
            std::vector<u8> payload;
            if (!ReadMessage(type, sid, ts, payload, 200)) continue;
            Dispatch(type, payload);
            if (m_published) break;
            if (m_state == StreamState::Failed) return false;
        }
        if (!m_published) {
            // 区分两种失败：服务器明确拒绝（有 onStatus）还是压根没回应。
            // 后者常见于 FMS 系接入端（需要 releaseStream/FCPublish 的登记）
            // 或 publish 发到了错误的 message stream id。
            std::wstring detail;
            if (!m_lastStatusCode.empty()) {
                detail = L"服务器拒绝了发布：" + U2W(m_lastStatusCode) + L" " +
                         U2W(m_lastStatusDesc);
            } else {
                detail = L"服务器未回应 publish（等了 5 秒无 onStatus）；"
                         L"若地址与密钥无误，可能是服务器要求 FMS 发布序列，"
                         L"或 createStream 未返回有效流 ID（当前 streamId=" +
                         std::to_wstring(m_streamId) + L"）";
            }
            Report(ErrCode::E301, detail);
            m_state = StreamState::Failed;
            return false;
        }
        SS_LOG_INFO("rtmp: publish 成功 stream=%s", m_streamName.c_str());
        return S_OK;
    }

    TcpTransport m_transport;
    StreamState m_state = StreamState::Idle;
    StreamErrorSink m_sink;
    RtmpTarget m_target;
    std::string m_app, m_streamName;
    u32 m_inChunkSize = 128;    // 对端 → 我：由对方的 SetChunkSize 决定
    u32 m_outChunkSize = 128;   // 我 → 对端：只由我们自己的 SetChunkSize 决定
    u32 m_peerWindow = 0;
    u64 m_ackedBytes = 0;   // 上次回 Acknowledgement 时的累计字节数
    u32 m_streamId = 0;
    std::string m_lastStatusCode, m_lastStatusDesc;   // 供 publish 失败时给出准确原因
    bool m_published = false;
    bool m_wsa = false;
    bool m_chunkPending = false;
    std::map<u32, ChunkState> m_states;
};

}  // namespace

std::unique_ptr<IStreamer> CreateRtmpStreamer() { return std::make_unique<RtmpStreamer>(); }

}  // namespace ss
