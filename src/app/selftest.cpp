#include <winsock2.h>  // 先于 windows.h：需要 WSAE* 常量
#include "ss/selftest.h"
#include "ss/audio_convert.h"

#include "ss/config.h"
#include "ss/error.h"
#include "ss/icodec.h"
#include "ss/log.h"
#include "ss/url.h"

#include <cstdio>
#include <string>
#include <vector>

namespace ss {

namespace {

constexpr int kWsaConnRefused = 10061;  // WSAECONNREFUSED
constexpr int kWsaConnReset = 10054;    // WSAECONNRESET

class Runner {
public:
    void Section(const char* name) {
        Emit("");
        Emit(std::string("-- ") + name + " --");
    }
    void Check(bool ok, const std::string& what, const std::string& detail = "") {
        if (ok) {
            ++passed;
            Emit("  [PASS] " + what);
        } else {
            ++failed;
            Emit("  [FAIL] " + what + (detail.empty() ? "" : "   <" + detail + ">"));
        }
    }
    void Info(const std::string& s) { Emit("        " + s); }
    std::string Report() const {
        std::string s;
        for (const auto& l : lines) {
            s += l;
            s += "\r\n";
        }
        return s;
    }
    int passed = 0;
    int failed = 0;

private:
    void Emit(const std::string& s) { lines.push_back(s); }
    std::vector<std::string> lines;
};

bool ReadAll(const std::wstring& path, std::string& out) {
    out.clear();
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[8192];
    DWORD n = 0;
    while (::ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) out.append(buf, n);
    ::CloseHandle(h);
    return true;
}

bool WriteText(const std::wstring& path, const std::string& body, bool withBom) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    if (withBom) {
        const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
        ::WriteFile(h, bom, 3, &w, nullptr);
    }
    ::WriteFile(h, body.data(), (DWORD)body.size(), &w, nullptr);
    ::CloseHandle(h);
    return true;
}

bool HasWarning(const ConfigLoadResult& r, WarnCode c) {
    for (const auto& w : r.warnings)
        if (w.code == c) return true;
    return false;
}

int CountWarnings(const ConfigLoadResult& r) { return (int)r.warnings.size(); }

std::wstring MakeCaseDir(const std::wstring& root, const wchar_t* name) {
    std::wstring d = JoinPath(root, name);
    ::CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

// ---------------- URL ----------------
struct UrlCase {
    const char* url;
    const char* key;
    const char* wantTarget;
    bool wantOk;
    const char* note;
};

const UrlCase kUrlCases[] = {
    {"rtmp://a.com/live", "abc123", "rtmp://a.com/live/abc123", true, "基本拼接"},
    {"rtmp://a.com/live/", "abc123", "rtmp://a.com/live/abc123", true, "尾斜杠不产生 //"},
    {"rtmp://a.com/live", "", "rtmp://a.com/live", true, "空密钥：原样使用"},
    {"rtmp://a.com/live/", "", "rtmp://a.com/live", true, "空密钥：去尾斜杠"},
    {"RTMP://A.COM/live", "k", "RTMP://A.COM/live/k", true, "scheme 大小写不敏感"},
    {"http://a.com/live", "k", "", false, "非法 scheme 拒绝"},
    {"rtmp://a.com:1936/live", "k", "rtmp://a.com:1936/live/k", true, "自定义端口"},
    {"rtmp://a.com/live", "k/with/slash", "rtmp://a.com/live/k/with/slash", true, "密钥不编码"},
    {"  rtmp://a.com/live  ", "  k  ", "rtmp://a.com/live/k", true, "两端 trim"},
    {"rtmp://", "k", "", false, "缺主机名"},
    {"rtmps://a.com/live", "k", "rtmps://a.com/live/k", true, "rtmps"},
    {"rtmp://a.com/live", "\xE5\xAF\x86\xE9\x92\xA5" "abc", "rtmp://a.com/live/\xE5\xAF\x86\xE9\x92\xA5" "abc",
     true, "UTF-8 密钥原样"},
};

void TestUrl(Runner& r) {
    r.Section("URL 拼接（§8.2.1）");
    for (const auto& c : kUrlCases) {
        RtmpTarget t = ParseRtmpTarget(c.url, c.key);
        if (!c.wantOk) {
            r.Check(!t.ok && !t.error.empty(), std::string("拒绝: ") + c.note,
                    t.ok ? ("意外成功 target=" + t.target) : "");
            continue;
        }
        r.Check(t.ok && t.target == c.wantTarget, std::string("接受: ") + c.note,
                t.ok ? ("got=" + t.target) : ("err=" + t.error));
    }

    // 附加断言
    {
        RtmpTarget t = ParseRtmpTarget("RTMP://A.COM/live", "k");
        r.Check(t.ok && t.host == "A.COM" && t.scheme == "rtmp", "host 保持原样 / scheme 归一");
        r.Check(t.hostLower == "a.com", "hostLower 供连接使用");
    }
    {
        RtmpTarget t = ParseRtmpTarget("rtmp://a.com:1936/live", "k");
        r.Check(t.ok && t.port == 1936 && t.portExplicit, "端口解析 1936");
    }
    {
        RtmpTarget t = ParseRtmpTarget("rtmps://a.com/live", "k");
        r.Check(t.ok && t.port == 443 && !t.portExplicit, "rtmps 缺省端口 443");
    }
    {
        RtmpTarget t = ParseRtmpTarget("rtmp://a.com/live", "abc123");
        r.Check(t.ok && t.app == "live" && t.streamName == "abc123", "app/stream 拆分");
    }
    {
        RtmpTarget t = ParseRtmpTarget("rtmp://a.com/live", "k/with/slash");
        r.Check(t.ok && t.app == "live" && t.streamName == "k/with/slash", "密钥含斜杠不改变 app");
    }
}

// ---------------- 配置 ----------------
void TestConfig(Runner& r, const std::wstring& root) {
    r.Section("配置解析（§8.2.2）");
    const std::wstring dir = MakeCaseDir(root, L"config");
    int idx = 0;
    auto load = [&](const std::string& body) -> ConfigLoadResult {
        wchar_t name[32];
        std::swprintf(name, 32, L"c%d.ini", idx++);
        std::wstring p = JoinPath(dir, name);
        if (!body.empty()) WriteText(p, body, false);
        return LoadConfig(p);
    };

    {  // 1 缺失文件
        ConfigLoadResult c = LoadConfig(JoinPath(dir, L"not_exist.ini"));
        r.Check(c.ok && !c.fileExisted && c.cfg.video.width == 1280 && c.cfg.video.fps == 30 &&
                    c.cfg.video.pipEnabled && c.cfg.video.bitrateKbps == 1200,
                "文件不存在 -> 全默认值");
    }
    {  // 2 fps=24
        ConfigLoadResult c = load("[video]\nfps=24\n");
        r.Check(c.ok && c.cfg.video.fps == 30 && HasWarning(c, WarnCode::W006),
                "fps=24 -> 30 + W006", "fps=" + std::to_string(c.cfg.video.fps));
    }
    {  // 3 fps=15
        ConfigLoadResult c = load("[video]\nfps=15\n");
        r.Check(c.ok && c.cfg.video.fps == 15, "fps=15 -> 15");
    }
    {  // 4 width=abc
        ConfigLoadResult c = load("[video]\nwidth=abc\n");
        r.Check(c.ok && c.cfg.video.width == 1280 && HasWarning(c, WarnCode::W006),
                "width=abc -> 1280 + W006", "w=" + std::to_string(c.cfg.video.width));
    }
    {  // 5 bitrate=0
        ConfigLoadResult c = load("[video]\nbitrate_kbps=0\n");
        r.Check(c.ok && c.cfg.video.bitrateKbps == 1200 && HasWarning(c, WarnCode::W006),
                "bitrate_kbps=0 -> 1200 + W006");
    }
    {  // 6 未知键
        ConfigLoadResult c = load("[video]\nfoo=bar\n");
        r.Check(c.ok && CountWarnings(c) == 0, "未知键被忽略且不报警",
                "warnings=" + std::to_string(CountWarnings(c)));
    }
    {  // 7 只有 [stream]
        ConfigLoadResult c = load("[stream]\nurl=rtmp://x/live\nkey=zz\n");
        r.Check(c.ok && c.cfg.stream.url == "rtmp://x/live" && c.cfg.stream.key == "zz" &&
                    c.cfg.video.width == 1280 && c.cfg.audio.bitrateKbps == 128,
                "只有 [stream] 时其余为默认值");
    }
    {  // 8 sample_rate 非 48000
        ConfigLoadResult c = load("[audio]\nsample_rate=44100\n");
        r.Check(c.ok && c.cfg.audio.sampleRate == 48000 && HasWarning(c, WarnCode::W006),
                "sample_rate=44100 -> 48000 + W006");
    }
    {  // 9 奇数宽取偶
        ConfigLoadResult c = load("[video]\nwidth=1281\n");
        r.Check(c.ok && c.cfg.video.width == 1280 && HasWarning(c, WarnCode::W006),
                "width=1281 -> 1280（NV12 要求偶数）");
    }
    {  // 10 注释与空行
        ConfigLoadResult c = load("# comment\n\n[video]\r\nfps = 15\r\n");
        r.Check(c.ok && c.cfg.video.fps == 15, "注释/空行/CRLF/空格容错");
    }
}

// ---------------- 错误码 ----------------
void TestErrorMapping(Runner& r) {
    r.Section("错误码映射（§8.2.7）");
    r.Check(MapCameraOpenHr((HRESULT)0x80070005L) == ErrCode::E103, "摄像头 E_ACCESSDENIED -> E103");
    r.Check(MapAudioDeviceHr((HRESULT)0x88890004L) == ErrCode::E104,
            "麦克风 AUDCLNT_E_DEVICE_INVALIDATED -> E104");
    r.Check(MapCameraOpenHr((HRESULT)0x80070490L) == ErrCode::E101, "摄像头设备不存在 -> E101");
    r.Check(MapSocketError(kWsaConnRefused) == ErrCode::E300, "连接被拒绝 -> E300");
    r.Check(MapSocketError(kWsaConnReset) == ErrCode::E302, "连接被重置 -> E302");
    r.Check(MapPublishStatus("NetStream.Publish.Start") == ErrCode::None,
            "Publish.Start -> 无错误");
    r.Check(MapPublishStatus("NetStream.Publish.BadName") == ErrCode::E301,
            "Publish.BadName -> E301");
    r.Check(MapTlsError(-2146893019L) == ErrCode::E303, "证书错误 -> E303");
    r.Check(MapUnknownHr((HRESULT)0x80004005L) == ErrCode::E500, "未识别 HRESULT -> E500");
    r.Check(std::wstring(ErrName(ErrCode::E301)) == L"E301", "ErrName(E301)");

    // 用户文案：每个错误码都必须有标题 / 说明 / 建议，且不能漏出技术术语
    {
        const ErrCode all[] = {ErrCode::E100, ErrCode::E101, ErrCode::E102, ErrCode::E103,
                               ErrCode::E104, ErrCode::E105, ErrCode::E200, ErrCode::E201,
                               ErrCode::E300, ErrCode::E301, ErrCode::E302, ErrCode::E303,
                               ErrCode::E400, ErrCode::E500};
        bool allOk = true;
        bool noJargon = true;
        bool distinct = true;
        for (ErrCode c : all) {
            const ErrMessage m = ErrMessageOf(c);
            if (!m.title || !*m.title || !m.detail || !*m.detail || !m.advice || !*m.advice)
                allOk = false;
            const std::wstring title = m.title ? m.title : L"";
            const std::wstring detail = m.detail ? m.detail : L"";
            const std::wstring advice = m.advice ? m.advice : L"";
            if (title.size() > 24 || detail == advice) distinct = false;
            const std::wstring all3 = title + detail + advice;
            if (all3.find(L"0x") != std::wstring::npos ||
                all3.find(L"HRESULT") != std::wstring::npos ||
                all3.find(L"E1") != std::wstring::npos)
                noJargon = false;
        }
        r.Check(allOk, "全部错误码都有标题/说明/建议");
        r.Check(noJargon, "用户文案不含 HRESULT/0x/错误码");
        r.Check(distinct, "标题简短且说明与建议不重复");
        r.Check(std::wstring(ErrMessageOf(ErrCode::E101).title) == L"打不开摄像头", "E101 标题");
        r.Check(std::wstring(ErrMessageOf(ErrCode::E300).title) == L"连不上服务器", "E300 标题");
    }
    AppError e;
    e.code = ErrCode::E101;
    r.Check(e.StatusText().find(L"E101") != std::wstring::npos, "StatusText 含错误码");
}

// ---------------- 音频格式转换 ----------------
void TestAudioConvert(Runner& r) {
    // 44.1k 立体声 16bit：1 秒输入应得到约 48000 输出帧
    ResampleState st;
    std::vector<i16> out;
    std::vector<i16> in(44100 * 2);
    for (int i = 0; i < 44100; ++i) {
        const i16 v = (i16)((i % 200) * 100 - 10000);
        in[(size_t)i * 2] = v;
        in[(size_t)i * 2 + 1] = v;
    }
    PcmFormat f;
    f.rate = 44100;
    f.channels = 2;
    f.bits = 16;
    const u32 n = AppendPcm48((const u8*)in.data(), 44100, f, st, out);
    r.Check(n >= 47000 && n <= 48500, "44.1k → 48k 重采样帧率正确");

    ResampleState st2;
    std::vector<i16> out2;
    const u32 n1 = AppendPcm48((const u8*)in.data(), 22050, f, st2, out2);
    const u32 n2 = AppendPcm48((const u8*)(in.data() + 22050 * 2), 22050, f, st2, out2);
    r.Check(n1 + n2 >= n - 2 && n1 + n2 <= n + 2, "重采样分块输入与整块输入等价");

    ResampleState st3;
    std::vector<i16> out3;
    std::vector<i16> mono(480, 1000);
    PcmFormat fm;
    fm.channels = 1;
    const u32 n3 = AppendPcm48((const u8*)mono.data(), 480, fm, st3, out3);
    r.Check(n3 == 480 && out3.size() == 960 && out3[0] == out3[1], "单声道复制到双声道");

    ResampleState st4;
    std::vector<i16> out4;
    u8 s24[3] = {0xFF, 0xFF, 0x7F};
    PcmFormat f24;
    f24.channels = 1;
    f24.bits = 24;
    AppendPcm48(s24, 1, f24, st4, out4);
    r.Check(!out4.empty() && out4[0] > 32000, "24-bit 样本解码正确");

    ResampleState st5;
    std::vector<i16> out5;
    float fv[2] = {0.5f, -0.5f};
    PcmFormat ff;
    ff.channels = 2;
    ff.bits = 32;
    ff.isFloat = true;
    AppendPcm48((const u8*)fv, 1, ff, st5, out5);
    r.Check(out5.size() == 2 && out5[0] > 16000 && out5[1] < -16000, "float32 样本解码正确");

    ResampleState st6;
    std::vector<i16> out6;
    float sur[6] = {0.8f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    PcmFormat f6;
    f6.channels = 6;
    f6.bits = 32;
    f6.isFloat = true;
    AppendPcm48((const u8*)sur, 1, f6, st6, out6);
    r.Check(out6.size() == 2 && out6[0] > 24000 && std::abs((int)out6[1]) < 200,
            "5.1 下混到双声道");

    // 波形一致性：恒定值输入时输出必须恒定（能抓到块边界插值跳变）
    {
        ResampleState sw;
        std::vector<i16> ow;
        std::vector<i16> src(4410 * 2);
        for (int i = 0; i < 4410; ++i) {
            src[(size_t)i * 2] = 12000;
            src[(size_t)i * 2 + 1] = 12000;
        }
        PcmFormat fw;
        fw.rate = 44100;
        fw.channels = 2;
        AppendPcm48((const u8*)src.data(), 2205, fw, sw, ow);
        AppendPcm48((const u8*)(src.data() + 2205 * 2), 2205, fw, sw, ow);
        int maxDev = 0;
        for (i16 v : ow) maxDev = std::max(maxDev, std::abs((int)v - 12000));
        r.Check(maxDev <= 1, "重采样块边界波形连续（无跳变）");
    }

    // 24-in-32：容器 32 位、有效 24 位（高 24 位对齐）
    {
        ResampleState s32;
        std::vector<i16> o32;
        i32 v = (i32)0x7FFFFF00;
        PcmFormat f32;
        f32.channels = 1;
        f32.bits = 32;
        AppendPcm48((const u8*)&v, 1, f32, s32, o32);
        r.Check(!o32.empty() && o32[0] > 32000, "32 位容器内 24 位有效样本解码正确");
    }

    // 5.0（无 LFE）：掩码 0x37 = FL|FR|FC|BL|BR
    {
        ResampleState s50;
        std::vector<i16> o50;
        float ch[5] = {0.5f, 0.0f, 0.0f, 0.0f, 0.0f};
        PcmFormat f50;
        f50.channels = 5;
        f50.bits = 32;
        f50.isFloat = true;
        f50.channelMask = 0x37;
        AppendPcm48((const u8*)ch, 1, f50, s50, o50);
        r.Check(o50.size() == 2 && o50[0] > 15000 && std::abs((int)o50[1]) < 200,
                "5.0 按通道掩码下混");

    // 7.1：后环绕与侧环绕必须相加（旧实现用 max 会丢掉其中一路）
    {
        ResampleState s71;
        std::vector<i16> o71;
        // 掩码 0x63F = FL|FR|FC|LFE|BL|BR|SL|SR，声道顺序 FL FR FC LFE BL BR SL SR
        float ch71[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.4f, 0.0f, 0.2f, 0.0f};
        PcmFormat f71;
        f71.channels = 8;
        f71.bits = 32;
        f71.isFloat = true;
        f71.channelMask = 0x63F;
        AppendPcm48((const u8*)ch71, 1, f71, s71, o71);
        // 期望 L ≈ 0.7071*(0.4+0.2) = 0.424 → ~13890；用 max 只有 0.283 → ~9270
        r.Check(o71.size() == 2 && o71[0] > 12000, "7.1 后环绕与侧环绕相加下混");
    }
    }
}
// ---------------- 脱敏 ----------------
void TestRedact(Runner& r) {
    r.Section("日志脱敏（§8.2.8）");
    const std::string secret = "SECRETKEY123";
    std::vector<std::string> s{secret};

    std::string out = Redact("url=rtmp://a.com/live/" + secret + " tail", s);
    r.Check(out.find(secret) == std::string::npos, "密钥子串被替换");
    r.Check(out.find("SE***23") != std::string::npos, "掩码形态为 前2***后2", out);

    std::vector<std::string> s2{"abcd"};
    std::string out2 = Redact("key=abcd", s2);
    r.Check(out2.find("abcd") == std::string::npos && out2.find("***") != std::string::npos,
            "短密钥(<5)整体替换为 ***", out2);

    std::vector<std::string> s3{"AAAAAAAA", "BBBBBBBB"};
    std::string out3 = Redact("x=AAAAAAAA y=BBBBBBBB", s3);
    r.Check(out3.find("AAAAAAAA") == std::string::npos &&
                out3.find("BBBBBBBB") == std::string::npos,
            "多个密钥同时脱敏", out3);

    r.Check(Redact("plain line", {}) == "plain line", "无密钥时原样输出");
}

// ---------------- 日志落盘与滚动 ----------------
void TestLogFile(Runner& r, const std::wstring& root) {
    r.Section("日志落盘 + 滚动（§4.8）");
    const std::wstring dir = MakeCaseDir(root, L"log");
    Logger& lg = Logger::Get();
    lg.Init(dir, LogLevel::Info);
    lg.ClearSecrets();
    lg.AddSecret("SECRETKEY123");
    lg.Write(LogLevel::Info, "start url=%s", "rtmp://a.com/live/SECRETKEY123");
    lg.Write(LogLevel::Warn, "warn test %d", 42);
    lg.Shutdown();

    std::string body;
    bool read = ReadAll(JoinPath(dir, L"app.log"), body);
    r.Check(read && !body.empty(), "app.log 已生成");
    r.Check(body.find("SECRETKEY123") == std::string::npos, "落盘内容不含明文密钥");
    r.Check(body.find("SE***23") != std::string::npos, "落盘内容含掩码");
    r.Check(body.find("[W]") != std::string::npos, "包含 WARN 级别标记");

    // P0 回归：生产路径用 RegisterUrlSecrets 注册后，URL 里的流名/密钥必须全部打码
    {
        Logger& l2 = Logger::Get();
        l2.Init(dir, LogLevel::Info);
        l2.ClearSecrets();
        RegisterUrlSecrets("rtmp://a.com/live/DEEPKEY999", "");
        l2.Write(LogLevel::Info, "connect url=%s done", "rtmp://a.com/live/DEEPKEY999");
        l2.Shutdown();
        std::string b2;
        ReadAll(JoinPath(dir, L"app.log"), b2);
        r.Check(b2.find("DEEPKEY999") == std::string::npos,
                "URL 里的流名被自动打码（RegisterUrlSecrets）");
        r.Check(b2.find("***") != std::string::npos, "URL 打码后仍保留掩码标记");
    }

    // 滚动：写超过 5 MB 后应产生 app.log.1
    const std::wstring dir2 = MakeCaseDir(root, L"roll");
    lg.Init(dir2, LogLevel::Info);
    std::string filler(3900, 'x');
    for (int i = 0; i < 1400; ++i) lg.Write(LogLevel::Info, "[%d] %s", i, filler.c_str());
    lg.Shutdown();
    r.Check(::GetFileAttributesW(JoinPath(dir2, L"app.log.1").c_str()) != INVALID_FILE_ATTRIBUTES,
            "超过 5 MB 后生成 app.log.1");
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    bool gotSize = ::GetFileAttributesExW(JoinPath(dir2, L"app.log").c_str(), GetFileExInfoStandard, &fad) != 0;
    u64 sz = gotSize ? (((u64)fad.nFileSizeHigh << 32) | fad.nFileSizeLow) : 0;
    r.Check(gotSize && sz <= 5ull * 1024 * 1024, "滚动后 app.log 未超限",
            std::to_string((unsigned long long)sz));
}

// ---------------- FLV 封装 ----------------
void TestFlv(Runner& r) {
    r.Section("FLV 封装黄金字节（§8.2.5）");
    auto mux = CreateFlvMuxer();
    const std::vector<u8> avcC{0x01, 0x64, 0x00, 0x1F, 0xFF, 0xE1, 0x00, 0x02,
                               0x67, 0x64, 0x00, 0x01, 0x00, 0x04, 0x68, 0xEE};
    mux->SetVideoConfig(avcC, 1280, 720, 30);
    mux->SetAudioConfig(std::vector<u8>{0x11, 0x90}, 48000, 2);

    auto h = mux->Header();
    const u8 want[] = {'F', 'L', 'V', 1, 0x05, 0, 0, 0, 9, 0, 0, 0, 0};
    bool hdrOk = (h.size() == sizeof(want));
    for (size_t i = 0; hdrOk && i < sizeof(want); ++i) hdrOk = (h[i] == want[i]);
    r.Check(hdrOk, "FLV 头 = 46 4C 56 01 05 00 00 00 09 00 00 00 00");

    EncodedPacket cfg;
    cfg.isConfig = true;
    cfg.data = avcC;
    auto vt = mux->VideoTag(cfg);
    const u32 bodyLen = 5 + (u32)avcC.size();
    r.Check(vt.size() == 11 + bodyLen + 4, "config tag 总长 = 11+body+4");
    r.Check(vt[0] == 9 && vt[1] == 0 && vt[2] == 0 && vt[3] == (u8)bodyLen, "tag 头 type/size");
    r.Check(vt[11] == 0x17 && vt[12] == 0x00, "视频 config 以 17 00 开头");
    r.Check(vt[13] == 0 && vt[14] == 0 && vt[15] == 0, "CTS 三字节为 0");
    r.Check(vt[16] == 0x01 && vt[17] == 0x64, "avcC 紧随其后");
    auto prev = [](const std::vector<u8>& v) {
        return ((u32)v[v.size() - 4] << 24) | ((u32)v[v.size() - 3] << 16) |
               ((u32)v[v.size() - 2] << 8) | v[v.size() - 1];
    };
    r.Check(prev(vt) == 11 + bodyLen, "PreviousTagSize 正确");

    EncodedPacket kf;
    kf.data = {0, 0, 0, 1, 0x65};
    kf.keyframe = true;
    kf.pts100 = kf.dts100 = 10000000;   // 1000 ms
    auto kt = mux->VideoTag(kf);
    r.Check(kt[11] == 0x17 && kt[12] == 0x01, "关键帧 17 01");
    r.Check(kt[4] == 0x00 && kt[5] == 0x03 && kt[6] == 0xE8 && kt[7] == 0x00,
            "时间戳 1000ms = 00 03 E8, ext 0");

    EncodedPacket dash;
    dash.data = {0, 0, 0, 1, 0x41};
    dash.pts100 = dash.dts100 = 0;
    auto dt = mux->VideoTag(dash);
    r.Check(dt[11] == 0x27 && dt[12] == 0x01, "非关键帧 27 01");

    EncodedPacket actx;
    actx.isConfig = true;
    actx.data = {0x11, 0x90};
    auto at = mux->AudioTag(actx);
    r.Check(at[11] == 0xAF && at[12] == 0x00 && at[13] == 0x11 && at[14] == 0x90,
            "AAC sequence header = AF 00 11 90");

    EncodedPacket araw;
    araw.data = {0xAA, 0xBB};
    auto at2 = mux->AudioTag(araw);
    r.Check(at2[11] == 0xAF && at2[12] == 0x01 && at2[13] == 0xAA, "AAC 裸帧 = AF 01 ...");

    auto meta = mux->Metadata();
    r.Check(meta[0] == 18, "metadata 是 script tag");
    const char* needle = "@setDataFrame";
    bool found = false;
    for (size_t i = 0; i + 13 < meta.size(); ++i) {
        if (std::memcmp(meta.data() + i, needle, 13) == 0) { found = true; break; }
    }
    r.Check(found, "metadata 含 @setDataFrame");
}
// ---------------- 基础工具 ----------------
void TestUtil(Runner& r) {
    r.Section("基础工具");
    r.Check(Trim("  a b  ") == "a b", "Trim 字符串");
    r.Check(ToLowerAscii("RTMPS") == "rtmps", "ToLowerAscii");
    r.Check(EqualsIgnoreCaseAscii("Rtmp", "rTMP"), "EqualsIgnoreCaseAscii");
    r.Check(W2U(U2W("中文abc")) == "中文abc", "UTF-8 <-> UTF-16 往返");
    r.Check(QpcNow100ns() > 0, "QpcNow100ns 非零");
    r.Check(FormatHr((HRESULT)0x80004005L) == "0x80004005", "FormatHr");
}

}  // namespace

int RunSelfTest(const std::wstring& transcriptPath) {
    Runner r;
    const std::wstring root = JoinPath(TempDir(), L"ss_l0_" + std::to_wstring(::GetCurrentProcessId()));
    ::CreateDirectoryW(root.c_str(), nullptr);

    r.Info("SimpleStreamer L0 selftest");
    r.Info("temp=" + W2U(root));

    TestUtil(r);
    TestUrl(r);
    TestConfig(r, root);
    TestErrorMapping(r);
    TestAudioConvert(r);
    TestFlv(r);
    TestRedact(r);
    TestLogFile(r, root);

    r.Section("汇总");
    r.Info("passed=" + std::to_string(r.passed) + " failed=" + std::to_string(r.failed));

    const std::string report = r.Report();
    if (!transcriptPath.empty()) WriteText(transcriptPath, report, true);

    HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut == nullptr || hOut == INVALID_HANDLE_VALUE) {
        if (::AttachConsole(ATTACH_PARENT_PROCESS)) {
            hOut = ::CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
        }
    }
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        ::WriteFile(hOut, report.data(), (DWORD)report.size(), &w, nullptr);
    }
    return r.failed;
}

}  // namespace ss
