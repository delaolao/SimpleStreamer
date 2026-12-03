#define _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS 1
#include "ss/smoke.h"

#include "ss/cfr.h"
#include "ss/icompositor.h"
#include "ss/icodec.h"
#include "ss/istreamer.h"
#include "ss/isource.h"
#include "ss/audio_mic_slot.h"
#include "ss/gpu.h"
#include "ss/log.h"

#include <winrt/base.h>
#include <d3d11.h>
#include <mfapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <chrono>
#include <vector>

namespace ss {

namespace {

struct FileWriter {
    HANDLE h = INVALID_HANDLE_VALUE;
    u64 bytes = 0;

    bool Open(const std::wstring& path) {
        h = ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
        return h != INVALID_HANDLE_VALUE;
    }
    bool Write(const void* p, size_t n) {
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD w = 0;
        if (!::WriteFile(h, p, (DWORD)n, &w, nullptr)) return false;
        bytes += w;
        return w == n;
    }
    bool WriteVec(const std::vector<u8>& v) { return Write(v.data(), v.size()); }
    void Close() {
        if (h != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }
    ~FileWriter() { Close(); }
};

bool CreateDevice(ComPtr<ID3D11Device>& dev, ComPtr<ID3D11DeviceContext>& ctx) {
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                  D3D_FEATURE_LEVEL_10_1};
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, _countof(levels),
                                     D3D11_SDK_VERSION, dev.GetAddressOf(), &got,
                                     ctx.GetAddressOf());
    if (FAILED(hr)) {
        SS_LOG_ERROR("smoke: D3D11CreateDevice %s", FormatHr(hr).c_str());
        return false;
    }
    SS_LOG_INFO("smoke: feature level 0x%04X", (unsigned)got);
    return true;
}

bool DumpNv12(ID3D11DeviceContext* ctx, ID3D11Texture2D* nv12, ID3D11Texture2D* staging,
              FileWriter& out, u32 w, u32 h, std::vector<u8>& scratch) {
    GpuGuard gpu;   // 立即上下文跨线程互斥：摄像头线程也在用同一个上下文
    ctx->CopyResource(staging, nv12);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return false;
    const u8* src = (const u8*)m.pData;
    const size_t ySize = (size_t)w * h;
    if (scratch.size() < ySize + ySize / 2) scratch.resize(ySize + ySize / 2);
    for (u32 y = 0; y < h; ++y)
        std::memcpy(scratch.data() + (size_t)y * w, src + (size_t)y * m.RowPitch, w);
    for (u32 y = 0; y < h / 2; ++y)
        std::memcpy(scratch.data() + ySize + (size_t)y * w,
                    src + (size_t)(h + y) * m.RowPitch, w);
    ctx->Unmap(staging, 0);
    return out.Write(scratch.data(), ySize + ySize / 2);
}

// 发送线程：网络 I/O 绝不阻塞管线。队列满时丢最旧（宁可断 GOP 也不无限涨内存），
// 并在日志里暴露丢弃计数——这是链路跟不上的唯一可信信号。
struct Sender {
    IStreamer* s = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    struct Item {
        std::vector<u8> tag;
        bool video = false;
    };
    std::deque<Item> q;
    size_t maxTags = 400;
    std::thread th;
    bool run = false;
    std::atomic<u64> sentTags{0}, droppedTags{0}, sentBytes{0};
    std::atomic<bool> failed{false};
    double sendSum = 0, sendMax = 0;
    u64 sendN = 0;

    void Start(IStreamer* streamer) {
        s = streamer;
        run = true;
        th = std::thread([this] {
            for (;;) {
                std::vector<u8> tag;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    cv.wait(lk, [this] { return !q.empty() || !run; });
                    if (!run && q.empty()) break;
                    tag = std::move(q.front().tag);
                    q.pop_front();
                }
                if (failed.load()) continue;
                if (!s || FAILED(s->Send(tag))) {
                    failed = true;
                    SS_LOG_ERROR("sender: 推流发送失败，后续数据不再发送");
                    continue;
                }
                sentBytes += tag.size();
                sentTags.fetch_add(1);
            }
        });
    }

    void Push(std::vector<u8>&& tag, bool video) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (q.size() >= maxTags) {
                // 拥塞时优先丢视频：音频断了听众立刻察觉，视频丢几帧只是花一下
                bool dropped = false;
                for (auto it = q.begin(); it != q.end(); ++it) {
                    if (it->video) {
                        q.erase(it);
                        droppedTags.fetch_add(1);
                        dropped = true;
                        break;
                    }
                }
                if (!dropped) {
                    q.pop_front();
                    droppedTags.fetch_add(1);
                }
            }
            q.push_back(Item{std::move(tag), video});
        }
        cv.notify_one();
    }

    size_t Depth() {
        std::lock_guard<std::mutex> lk(mu);
        return q.size();
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lk(mu);
            run = false;
            q.clear();          // 丢弃未发送的积压，停止要快
        }
        cv.notify_all();
        if (th.joinable()) th.join();
    }
};
// 音频线程与主管线之间的 PCM 交接（48k/2ch/s16）
struct PcmQueue {
    std::mutex mu;
    std::deque<i16> data;
    size_t capSamples = 48000;
    u64 dropped = 0;

    void Push(const i16* p, int frames) {
        std::lock_guard<std::mutex> lk(mu);
        const size_t total = data.size() / 2 + (size_t)frames;
        if (total > capSamples && !data.empty()) {
            size_t drop = total - capSamples;
            if (drop > data.size() / 2) drop = data.size() / 2;
            data.erase(data.begin(), data.begin() + (long)(drop * 2));
            dropped += drop;
        }
        data.insert(data.end(), p, p + (size_t)frames * 2);
    }
    size_t Drain(i16* dst, size_t maxFrames) {
        std::lock_guard<std::mutex> lk(mu);
        const size_t avail = data.size() / 2;
        const size_t n = (avail < maxFrames) ? avail : maxFrames;
        if (n) {
            std::copy(data.begin(), data.begin() + (long)(n * 2), dst);
            data.erase(data.begin(), data.begin() + (long)(n * 2));
        }
        return n;
    }
};

}  // namespace

const wchar_t* RunStateText(RunState s) {
    switch (s) {
        case RunState::Idle: return L"未推流";
        case RunState::Connecting: return L"连接中…";
        case RunState::Streaming: return L"推流中";
        case RunState::Stopping: return L"正在停止…";
        case RunState::Error: return L"错误";
    }
    return L"未推流";
}

static std::mutex g_gpuLock;

// 测试钩子：SS_SIMULATE_CAM_LOST=1 时强制"摄像头失联"，用于验证冻结提示
static bool CameraLostForTest(ICameraSource* cam) {
    static const bool sim = [] {
        wchar_t b[8]{};
        return ::GetEnvironmentVariableW(L"SS_SIMULATE_CAM_LOST", b, 8) > 0;
    }();
    if (sim) return true;
    return cam && cam->Lost();
}

int RunSmoke(const SmokeOptions& opt) {
    RegisterUrlSecrets(opt.rtmpUrl, opt.rtmpKey);   // 先脱敏，再写任何日志
    SetGpuLock(&g_gpuLock);
    auto SetState = [&](RunState s) {
        if (opt.onState) opt.onState(s);
    };
    std::thread micTimer;   // 测试钩子线程，收尾时 join
    auto Fail = [&](ErrCode c, const std::wstring& d) {
        if (opt.onError) opt.onError(c, d);
    };
    // 可选源失效只降级，不算推流失败（§3.8）：桌面 + 其余声音继续。
    auto Degrade = [&](ErrCode c, const std::wstring& d) {
        if (opt.onDegraded) opt.onDegraded(c, d);
    };
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (winrt::hresult_error const& e) {
        SS_LOG_WARN("smoke: init_apartment %s（可能已初始化）", FormatHr(e.code()).c_str());
    }
    HRESULT hr = ::MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) {
        SS_LOG_ERROR("smoke: MFStartup %s", FormatHr(hr).c_str());
        return 1;
    }

    int rc = 1;
    bool skipMfShutdown = false;   // 采集线程被放弃时不能调 MFShutdown
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    std::unique_ptr<IDesktopSource> desktop;
    std::unique_ptr<ICameraSource> camera;
    std::unique_ptr<IAudioSource> audio;
    std::unique_ptr<IVideoCompositor> comp;
    std::unique_ptr<IVideoEncoder> venc;
    std::unique_ptr<IAudioEncoder> aenc;
    std::unique_ptr<IFlvMuxer> mux;
    std::unique_ptr<IStreamer> strm;
    Sender sender;
    std::thread audioThread;
    std::atomic<bool> audioRun{false};
    std::atomic<u64> audioFrames{0};
    std::atomic<double> audioPeak{0};
    PcmQueue pcmQ;
    FileWriter pcmFile;
    FileWriter out;
    FileWriter flv;
    FileWriter meta;

    RawFrame lastDesktop, lastCamera;
    bool haveDesktop = false, haveCamera = false;
    u64 written = 0, emptyTicks = 0, tags = 0, videoPkts = 0, audioPkts = 0, sentBytes = 0;
    double composeMs = 0, dumpMs = 0;
    bool videoCfgWritten = false, audioCfgWritten = false;
    // 视频序列头必须最先发。硬件编码器初始化时常常还拿不到 avcC，
    // 这时把元数据和音频序列头先攒着，等首个视频配置出来再按序补发。
    std::vector<std::vector<u8>> pendingTags;
    std::vector<std::vector<u8>> pendingAudio;   // 序列头未发出前暂存的音频帧

    do {
        if (!CreateDevice(dev, ctx)) break;

        // ---- 桌面 ----
        desktop = CreateWgcDesktopSource();
        if (!desktop) break;
        desktop->SetErrorSink([&](ErrCode c, const std::wstring& d) {
            SS_LOG_ERROR("desktop error %s: %s", W2U(ErrName(c)).c_str(), W2U(d).c_str());
            Fail(c, d);
            SetState(RunState::Error);
        });
        if (FAILED(desktop->AttachDevice(dev.Get()))) break;
        std::vector<MonitorInfo> mons;
        desktop->EnumerateMonitors(mons);
        for (auto& m : mons)
            SS_LOG_INFO("monitor[%d] %s %dx%d primary=%d", m.index, W2U(m.deviceName).c_str(),
                        m.Width(), m.Height(), m.isPrimary ? 1 : 0);
        if (FAILED(desktop->Start(opt.monitorIndex, opt.fps))) break;

        // ---- 摄像头（可选）----
        bool camRetrying = false;
        bool camGiveUp = false;
        u64 camLostSinceMs = 0;
        u64 camLastTryMs = 0;
        int camAttempts = 0;
        std::function<bool()> StartCamera;   // 断线重连时复用同一条创建路径
        if (opt.useCamera) {
            // 创建摄像头采集对象。开播时调用一次；断线重连时再调用 ——
            // 复用同一条已验证的路径，不引入新的采集写法。
            // 只负责"造一个新的采集对象"，不碰旧的 —— 旧的继续提供冻结画面和失联状态，
            // 新的建成功才替换，避免拔线期间画面/提示一起消失。
            StartCamera = [&]() -> bool {
                auto nc = CreateMfCameraSource();
                if (!nc) return false;
                // 建立期间先挂静默回调：失败时不要弹出"打不开摄像头"，那只在首次开播才该提示
                nc->SetErrorSink([](ErrCode, const std::wstring&) {});
                if (FAILED(nc->AttachDevice(dev.Get()))) return false;
                bool converted = false;
                if (FAILED(nc->Start(opt.cameraId, converted))) return false;
                nc->SetErrorSink([&](ErrCode c, const std::wstring& d) {
                    SS_LOG_ERROR("camera error %s: %s", W2U(ErrName(c)).c_str(), W2U(d).c_str());
                    Degrade(c, d);
                });
                if (camera) {
                    camera->SetErrorSink(ErrorSink{});
                    camera->Stop();
                }
                camera = std::move(nc);
                SS_LOG_INFO("smoke: camera started converted=%d", converted ? 1 : 0);
                return true;
            };
            StartCamera();
        }

        // ---- 麦克风（可选）----
        // ---- 声音：系统声音（常开）+ 麦克风（可随时开关）----
        // 设计：音轨永远存在。麦克风是一个可开关的输入槽，闭麦时它输出静音，
        // 但不中断音频流——否则服务端（如 Owncast 的 -map a:0）会直接转码失败。
        std::unique_ptr<IAudioSource> base;
        std::unique_ptr<MicSlot> micSlot;
        MicSlot* micSlotRaw = nullptr;

        if (opt.useSystemAudio) {
            base = CreateWasapiAudioSource();
            if (base) {
                base->SetErrorSink([&](ErrCode c, const std::wstring& d) {
                    SS_LOG_ERROR("loopback error %s: %s", W2U(ErrName(c)).c_str(), W2U(d).c_str());
                    Degrade(c, d);
                });
                if (FAILED(base->Start(kLoopbackDeviceId))) {
                    SS_LOG_ERROR("smoke: 系统声音启动失败");
                    base.reset();
                }
            }
        }

        if (opt.useMic) {
            micSlot = CreateMicSlot(opt.micId);
            if (micSlot) {
                micSlot->SetErrorSink([&](ErrCode c, const std::wstring& d) {
                    // 麦克风打开失败不该中断推流：提示后继续，音轨保持静音
                    SS_LOG_WARN("smoke: 麦克风不可用，推流继续（该路为静音）");
                    Degrade(c, d);   // 降级：推流继续，只在状态栏提示
                });
                micSlot->Start(L"");   // 启动控制线程（不打开设备）
                micSlot->SetEnabled(opt.micOnAtStart);
                micSlotRaw = micSlot.get();
            }
        }

        // 两路都没有：补一条静音轨，保证音轨存在
        if (!base && !micSlot && !opt.allowNoAudioTrack) {
            base = CreateSilentAudioSource();
            if (base) base->Start(L"");
            SS_LOG_WARN("smoke: 没有可用的声音源，改用静音音轨（避免服务端转码失败）");
        }
        if (!base && !micSlot) SS_LOG_WARN("smoke: 按要求不发送音轨（--no-audio，仅诊断用）");

        {
            // 关键：即使只有一路音源，也套一层混音器（另一路补"静音源"）。
            // 混音器按墙钟产出，而 WASAPI 回环在播放设备空闲时不产生数据包。
            // 之前系统声音作为唯一音源时，空闲期间一个 AAC 帧都不出，音频时间线被压缩，
            // 实测 7 秒推流只有 4.8 秒音频（首个 tag 0ms、最后 4778ms）→ 音画不同步。
            auto MakeSilence = []() -> std::unique_ptr<IAudioSource> {
                auto s = CreateSilentAudioSource();
                if (s && FAILED(s->Start(L""))) s.reset();
                return s;
            };

            if (base && micSlot) {
                audio = CreateMixedAudioSource(std::move(base), std::move(micSlot));
                if (audio) audio->Start(L"");
            } else if (base) {
                if (auto sil = MakeSilence()) {
                    audio = CreateMixedAudioSource(std::move(base), std::move(sil));
                    if (audio) audio->Start(L"");
                } else {
                    audio = std::move(base);
                }
            } else if (micSlot) {
                if (auto sil = MakeSilence()) {
                    audio = CreateMixedAudioSource(std::move(micSlot), std::move(sil));
                    if (audio) audio->Start(L"");
                } else {
                    audio = std::move(micSlot);
                }
            }
        }
        // ---- 合成器 ----
        comp = CreateD3DCompositor();
        hr = comp->Init(dev.Get(), ctx.Get(), (u32)opt.width, (u32)opt.height, opt.pip);
        if (FAILED(hr)) {
            Fail(ErrCode::E500, L"视频合成器初始化失败（显卡驱动异常）");
            rc = 2;
            SS_LOG_ERROR("smoke: compositor init %s", FormatHr(hr).c_str());
            break;
        }

        // ---- 输出目标 ----
        const bool wantNv12 = !opt.outFile.empty();
        const bool wantFlv = !opt.flvFile.empty();
        const bool wantRtmp = !opt.rtmpUrl.empty();
        if (wantNv12 && !out.Open(opt.outFile)) {
            Fail(ErrCode::E500, L"无法创建 NV12 输出文件；请检查路径是否可写");
            rc = 2;
            SS_LOG_ERROR("smoke: 无法创建 NV12 输出");
            break;
        }
        if (wantNv12) meta.Open(opt.outFile + L".meta.txt");

        // 统一的"打一个 FLV tag 出去"的出口：文件 / RTMP 可同时存在
        auto SinkTag = [&](const std::vector<u8>& tag) {
            if (flv.h != INVALID_HANDLE_VALUE) flv.WriteVec(tag);
            if (strm) sender.Push(std::vector<u8>(tag), (tag[0] & 0x1F) == 9);
            ++tags;
        };

        // ---- 编码器 ----
        if (wantFlv || wantRtmp) {
            venc = CreateMfH264Encoder();
            if (!venc) break;
            venc->AttachDevice(dev.Get(), ctx.Get());
            std::vector<u8> avcC;
            hr = venc->Init((u32)opt.width, (u32)opt.height, (u32)opt.fps, opt.videoKbps, avcC);
            if (FAILED(hr)) {
                Fail(ErrCode::E200, L"视频编码器初始化失败；可设置环境变量 SS_FORCE_SW_ENCODER=1 改用软件编码");
                rc = 2;
                SS_LOG_ERROR("smoke: 视频编码器初始化失败 %s", FormatHr(hr).c_str());
                break;
            }

            std::vector<u8> asc;
            if (audio) {
                aenc = CreateMfAacEncoder();
                if (aenc) {
                    hr = aenc->Init(opt.audioKbps, asc);
                    if (FAILED(hr)) {
                        SS_LOG_ERROR("smoke: 音频编码器初始化失败，改为纯视频");
                        aenc.reset();
                    }
                }
            }

            mux = CreateFlvMuxer();
            mux->SetVideoConfig(avcC, (u32)opt.width, (u32)opt.height, (u32)opt.fps);
            if (aenc) mux->SetAudioConfig(asc, fmt::kAacSampleRate, fmt::kAacChannels);

            if (wantFlv) {
                if (!flv.Open(opt.flvFile)) {
                    Fail(ErrCode::E500, L"无法创建 FLV 输出文件；请检查路径是否可写");
                    rc = 2;
                    SS_LOG_ERROR("smoke: 无法创建 FLV 输出");
                    break;
                }
                flv.WriteVec(mux->Header());   // 文件才需要 FLV 头；RTMP 用握手代替
            }

            // ---- RTMP ----
            if (wantRtmp) {
                SetState(RunState::Connecting);
                strm = CreateRtmpStreamer();
                if (!strm) break;
                strm->SetErrorSink([&](ErrCode c, const std::wstring& d) {
                    SS_LOG_ERROR("rtmp error %s: %s", W2U(ErrName(c)).c_str(), W2U(d).c_str());
                    Fail(c, d);
                });
                hr = strm->Connect(opt.rtmpUrl, opt.rtmpKey, 8000);
                if (FAILED(hr)) {
                    SS_LOG_ERROR("smoke: RTMP 连接失败");
                    Fail(ErrCode::E300, L"连不上推流服务器；请检查地址、端口与网络");
                    rc = 2;
                    strm.reset();
                    break;
                }
                hr = strm->Publish(std::string());
                if (FAILED(hr)) {
                    SS_LOG_ERROR("smoke: RTMP 发布失败");
                    Fail(ErrCode::E301, L"服务器拒绝发布；请检查推流密钥是否正确");
                    rc = 2;
                    strm.reset();
                    break;
                }
                sender.Start(strm.get());
            }

            // 视频 sequence header 必须最先发：某些解码端（如 Owncast 的 ffmpeg）
            // 在头部解析窗口内看不到 SPS/PPS 就直接放弃。
            if (!avcC.empty()) {
                EncodedPacket cfg;
                cfg.isConfig = true;
                cfg.data = avcC;
                SinkTag(mux->VideoTag(cfg));
                videoCfgWritten = true;
            }
            mux->SetBitrateHint((u32)opt.videoKbps, (u32)(aenc ? opt.audioKbps : 0));
            if (videoCfgWritten) {
                SinkTag(mux->Metadata());
            } else {
                pendingTags.push_back(mux->Metadata());   // 等视频配置先发
            }
            if (aenc && !asc.empty()) {
                EncodedPacket cfg;
                cfg.isConfig = true;
                cfg.data = asc;
                if (videoCfgWritten) {
                    SinkTag(mux->AudioTag(cfg));
                } else {
                    pendingTags.push_back(mux->AudioTag(cfg));
                }
                audioCfgWritten = videoCfgWritten;   // 排队时不算已发出
            }
            SS_LOG_INFO("smoke: 编码输出 avcC=%zu asc=%zu flv=%d rtmp=%d", avcC.size(), asc.size(),
                        wantFlv ? 1 : 0, wantRtmp ? 1 : 0);
        }

        // ---- 音频线程 ----
        if (audio) {
            if (wantNv12) pcmFile.Open(opt.outFile + L".pcm");
            audioRun = true;
            audioThread = std::thread([&] {
                // 不要在这里启用 MMCSS（AvSetMmThreadCharacteristics）：实测会让进程在退出时
                // 在 ntdll 里触发断言崩溃（0xC000070A / 0xC000000D，约 25% 概率）。
                std::vector<i16> buf(1024 * 2);
                while (audioRun.load(std::memory_order_relaxed)) {
                    int n = audio->Read(buf.data(), 1024, 100);
                    if (n <= 0) continue;
                    audioFrames.fetch_add((u64)n, std::memory_order_relaxed);
                    double peak = audioPeak.load(std::memory_order_relaxed);
                    for (int i = 0; i < n * 2; ++i) {
                        double v = std::abs((double)buf[i]) / 32768.0;
                        if (v > peak) peak = v;
                    }
                    audioPeak.store(peak, std::memory_order_relaxed);
                    if (pcmFile.h != INVALID_HANDLE_VALUE)
                        pcmFile.Write(buf.data(), (size_t)n * 2 * sizeof(i16));
                    if (aenc) pcmQ.Push(buf.data(), n);

                }
            });

        }

        // ---- NV12 暂存纹理 ----
        ComPtr<ID3D11Texture2D> staging;
        std::vector<u8> scratch;
        if (wantNv12) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = (UINT)opt.width;
            sd.Height = (UINT)opt.height;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_NV12;
            sd.SampleDesc = {1, 0};
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(dev->CreateTexture2D(&sd, nullptr, staging.GetAddressOf()))) {
                Fail(ErrCode::E500, L"创建画面暂存纹理失败（显存不足或显卡驱动异常）");
                rc = 2;
                SS_LOG_ERROR("smoke: 创建暂存纹理失败");
                break;
            }
        }

        // 等桌面首帧再启动计时
        for (int i = 0; i < 200 && !haveDesktop; ++i) {
            RawFrame df;
            if (desktop->TryGetLatest(df)) {
                lastDesktop = std::move(df);
                haveDesktop = true;
            } else {
                ::Sleep(10);
            }
        }
        if (!haveDesktop) {
            Fail(ErrCode::E100, L"2 秒内没有采到桌面画面；请检查是否锁屏或被安全软件拦截");
            rc = 2;
            SS_LOG_ERROR("smoke: 2 秒内没有采到桌面帧");
            break;
        }

        CfrPacer pacer;
        if (!pacer.Init(opt.fps)) break;

        const i64 totalTicks = (i64)opt.seconds * opt.fps;
        // 音频线程比正式计时早启动约 100–300ms，速率自检要扣掉这段预采集
        const u64 audioFramesAtStart = audioFrames.load(std::memory_order_relaxed);
        const u64 loopStartMs = ::GetTickCount64();
        std::string ptsCsv;
        std::vector<i16> audioBuf(48000 * 2);

        SS_LOG_INFO("smoke: 开始 %d 秒 @%dfps %dx%d pip=%d flv=%d rtmp=%d", opt.seconds, opt.fps,
                    opt.width, opt.height, opt.pip ? 1 : 0, wantFlv ? 1 : 0, wantRtmp ? 1 : 0);
        SetState(wantRtmp ? RunState::Streaming : RunState::Idle);

        // 指标统计窗口
        u64 statFrames = 0;
        double sumGet = 0, sumComp = 0, sumSub = 0, sumAud = 0;
        double maxGet = 0, maxSub = 0;
        u64 perfN = 0;
        u64 lastPerfMs = ::GetTickCount64();
        u64 lastSendMs = ::GetTickCount64();
        int micApplied = opt.micOnAtStart ? 1 : 0;
        // 没有外部控制时用本地开关；--mic-toggle-at N 用于无头验证
        std::atomic<int> localMic{opt.micOnAtStart ? 1 : 0};
        std::atomic<int>* micReq = opt.micOn ? opt.micOn : &localMic;
        if (opt.micToggleAtSec >= 0) {
            const int at = opt.micToggleAtSec;
            micTimer = std::thread([&localMic, at] {
                std::this_thread::sleep_for(std::chrono::seconds(at));
                localMic = 1;
                SS_LOG_INFO("smoke: 测试钩子——第 %d 秒自动开麦", at);
            });
        }
        double audioPeakWin = 0;
        u64 statSentBytes = 0;
        u64 lastStatMs = ::GetTickCount64();

        i64 tick = pacer.WaitNext();
        while ((totalTicks <= 0 || tick < totalTicks) &&
               !(opt.cancel && opt.cancel->load(std::memory_order_relaxed))) {
            // 推流中途断开：立刻按 E302 结束，不继续编码空转
            if (strm && sender.failed.load()) {
                SS_LOG_ERROR("%s 推流中途断开（E302）", W2U(ErrName(ErrCode::E302)).c_str());
                rc = 2;
                break;
            }
            const i64 tA0 = QpcNow100ns();
            if (aenc) {

                const size_t n = pcmQ.Drain(audioBuf.data(), 4800);
                if (n > 0) {
                    aenc->Submit(audioBuf.data(), (int)n, 0);
                    EncodedPacket ap;
                    while (aenc->Poll(ap)) {
                        if (!ap.isConfig) {
                            if (!audioCfgWritten) {
                                // 视频序列头还没就位：先攒着；攒满就丢（几毫秒音频），
                                // 绝不能提前发 —— 否则会出现"音频帧早于音频序列头"。
                                if (pendingAudio.size() < 128) pendingAudio.push_back(mux->AudioTag(ap));
                                ++audioPkts;
                                continue;
                            }
                            SinkTag(mux->AudioTag(ap));
                            ++audioPkts;
                        }

                    }
                }
            }
            const i64 tA1 = QpcNow100ns();

            const i64 tG0 = QpcNow100ns();
            RawFrame df;
            // ---- 摄像头断线自动重连 ----
            // 采集对象自己不做重启（那样改会坏掉读帧），改为整对象重建：
            // 走的就是开播时那条已验证的路径。
            if (StartCamera) {
                if (camera && camera->Lost()) camRetrying = true;
                if (camRetrying && !camGiveUp) {
                    const u64 nowMs = ::GetTickCount64();
                    if (!camLostSinceMs) camLostSinceMs = nowMs;
                    if (nowMs - camLastTryMs >= 2000) {
                        camLastTryMs = nowMs;
                        ++camAttempts;
                        SS_LOG_WARN("camera: 尝试重建采集（第 %d 次）", camAttempts);
                        if (StartCamera()) {
                            camRetrying = false;
                            camLostSinceMs = 0;
                            camAttempts = 0;
                            SS_LOG_INFO("camera: 重建成功，恢复出帧");
                            if (opt.onDegraded) opt.onDegraded((ErrCode)-1, L"");
                        } else if (nowMs - camLostSinceMs > 60000) {
                            camGiveUp = true;
                            SS_LOG_ERROR("camera: 60 秒未能恢复，放弃（请重新开始推流）");
                        }
                    }
                }
            }

            if (desktop->TryGetLatest(df)) {
                lastDesktop = std::move(df);
                haveDesktop = true;
            }
            if (camera) {
                RawFrame cf;
                if (camera->TryGetLatest(cf)) {
                    lastCamera = std::move(cf);
                    haveCamera = true;
                }
            }

            const i64 tG1 = QpcNow100ns();

            if (haveDesktop) {
                ID3D11Texture2D* nv12 = nullptr;
                const i64 t0 = QpcNow100ns();
                hr = comp->Compose(lastDesktop.tex.Get(),
                                   (opt.pip && haveCamera) ? lastCamera.tex.Get() : nullptr, &nv12,
                                   (opt.pip && haveCamera) ? lastCamera.fence.get() : nullptr,
                                       CameraLostForTest(camera.get()));
                const i64 t1 = QpcNow100ns();
                if (SUCCEEDED(hr) && nv12) {
                    if (wantNv12 &&
                        DumpNv12(ctx.Get(), nv12, staging.Get(), out, (u32)opt.width,
                                 (u32)opt.height, scratch)) {
                        ++written;
                        ptsCsv += std::to_string(pacer.Pts100(tick) / 10000);
                        ptsCsv += ',';
                    }
                    if (venc) {
                        venc->Submit(nv12, pacer.Pts100(tick));
                        EncodedPacket vp;
                        while (venc->Poll(vp)) {
                            if (vp.isConfig) {
                                if (!videoCfgWritten) {
                                    SinkTag(mux->VideoTag(vp));
                                    videoCfgWritten = true;
                                    // 视频配置已就位：补发此前攒下的元数据/音频序列头
                                    for (auto& pt : pendingTags) SinkTag(pt);
                                    audioCfgWritten = true;
                                    for (auto& at : pendingAudio) SinkTag(at);
                                    pendingAudio.clear();
                                    pendingTags.clear();
                                }
                                continue;
                            }
                            SinkTag(mux->VideoTag(vp));
                            ++videoPkts;
                            ++statFrames;
                        }
                    }
                }
                composeMs += (double)(t1 - t0) / 10000.0;
                dumpMs += (double)(QpcNow100ns() - t1) / 10000.0;

                sumGet += (double)(tG1 - tG0) / 10000.0;
                sumComp += (double)(t1 - t0) / 10000.0;
                sumSub += (double)(QpcNow100ns() - t1) / 10000.0;
                sumAud += (double)(tA1 - tA0) / 10000.0;
                if (sumGet > 0) {}
                maxGet = std::max(maxGet, (double)(tG1 - tG0) / 10000.0);
                maxSub = std::max(maxSub, (double)(QpcNow100ns() - t1) / 10000.0);
                ++perfN;
            } else {
                ++emptyTicks;
            }

            // 每 5 秒打印一次分段耗时（定位掉帧发生在哪一段）
            const u64 perfNow = ::GetTickCount64();
            // 每 5 秒打印一次发送线程开销
            if (perfNow - lastSendMs >= 5000 && sender.sendN > 0) {
                SS_LOG_INFO("send: n=%llu %.2f/%.2f ms/tag (均/最大)", (unsigned long long)sender.sendN,
                            sender.sendSum / (double)sender.sendN, sender.sendMax);
                sender.sendSum = 0;
                sender.sendMax = 0;
                sender.sendN = 0;
                lastSendMs = perfNow;
            }
            if (perfNow - lastPerfMs >= 5000 && perfN > 0) {
                SS_LOG_INFO(
                    "perf: n=%llu get=%.2f/%.2f compose=%.2f submit+sink=%.2f/%.2f audio=%.2f peak=%.0fdB "
                    "(均/最大 ms)",
                    (unsigned long long)perfN, sumGet / (double)perfN, maxGet,
                    sumComp / (double)perfN, sumSub / (double)perfN, maxSub,
                    sumAud / (double)perfN,
                    audioPeakWin > 0 ? 20.0 * std::log10(audioPeakWin / 32768.0) : -999.0);
                audioPeakWin = 0;
                sumGet = sumComp = sumSub = sumAud = 0;
                maxGet = maxSub = 0;
                perfN = 0;
                lastPerfMs = perfNow;
            }

            // 应用麦克风开关请求（GUI 按钮/热键改变时生效）
            if (micSlotRaw && micReq) {
                const int want = micReq->load(std::memory_order_relaxed);
                if (want != micApplied) {
                    micApplied = want;
                    micSlotRaw->SetEnabled(want != 0);
                }
            }

            // 每秒汇报一次真实指标
            const u64 nowMs = ::GetTickCount64();
            if (nowMs - lastStatMs >= 1000 && opt.onStats) {
                const double secs = (nowMs - lastStatMs) / 1000.0;
                RunStats st;
                st.fps = statFrames / secs;
                st.frames = videoPkts;
                const u64 sentNow = sender.sentBytes.load();
                st.kbps = (u32)((sentNow - statSentBytes) * 8 / 1000.0 / secs);
                st.droppedTags = sender.droppedTags.load();
                st.micState = micSlotRaw ? micSlotRaw->State() : -1;
                statFrames = 0;
                statSentBytes = sentNow;
                lastStatMs = nowMs;
                opt.onStats(st);
            }
            tick = pacer.WaitNext();
        }

        // 收尾：冲净编码器
        if (venc) {
            venc->Drain();
            EncodedPacket vp;
            while (venc->Poll(vp)) {
                if (vp.isConfig) continue;
                SinkTag(mux->VideoTag(vp));
                ++videoPkts;
            }
        }
        if (aenc) {
            const size_t n = pcmQ.Drain(audioBuf.data(), 4800);
            if (n > 0) aenc->Submit(audioBuf.data(), (int)n, 0);
            aenc->Drain();
            EncodedPacket ap;
            while (aenc->Poll(ap)) {
                if (!ap.isConfig) {
                        if (!audioCfgWritten && pendingAudio.size() < 128) {
                            // 视频序列头还没就位时音频序列头在排队，
                            // 这里先把帧攒住，否则 FLV 会出现"帧在前、头在后"。
                            pendingAudio.push_back(mux->AudioTag(ap));
                        } else {
                            SinkTag(mux->AudioTag(ap));
                        }
                    ++audioPkts;
                }
            }
        }
        if (audio) {
            audioRun = false;
            if (audioThread.joinable()) audioThread.join();
        }

        double peak = audioPeak.load();
        const double avgCompose = written ? composeMs / written : 0;
        const double avgDump = written ? dumpMs / written : 0;
        char line[320];
        std::snprintf(line, sizeof(line),
                      "frames=%llu expected=%lld empty=%llu desktop=%llu camera=%llu "
                      "compose=%.2fms dump=%.2fms skipped=%lld camdrop=%llu",
                      (unsigned long long)written, (long long)totalTicks,
                      (unsigned long long)emptyTicks,
                      (unsigned long long)(desktop ? desktop->FrameCount() : 0),
                      (unsigned long long)(camera ? camera->FrameCount() : 0), avgCompose,
                      avgDump, (long long)pacer.SkippedTicks(),
                      (unsigned long long)(camera ? camera->SkippedFrames() : 0));
        SS_LOG_INFO("smoke: %s", line);
        // 音频速率自检：帧数应与时长基本一致（48 kHz）。
        // 补零凑块、丢帧、重采样错误都会让这个比值明显偏离 1，直接告警。
        {
            const double secs = (double)(::GetTickCount64() - loopStartMs) / 1000.0;
            const double af = (double)(audioFrames.load() - audioFramesAtStart);
            if (secs > 1.0 && af > 0) {
                const double ratio = af / (secs * 48000.0);
                if (ratio < 0.8 || ratio > 1.25) {
                    SS_LOG_WARN("smoke: 音频速率异常 %.2f×（%.0f 帧 / %.1f 秒），"
                                "可能存在补零或丢帧",
                                ratio, af, secs);
                } else {
                    SS_LOG_INFO("smoke: 音频速率 %.2f×（正常）", ratio);
                }
            }
        }
        if (audio) {
            std::wstring fd; u64 dropped = 0;
            audio->GetStats(fd, dropped);
            SS_LOG_INFO("smoke: 混音诊断 %s", W2U(fd).c_str());
        }
        SS_LOG_INFO("smoke: audio frames=%llu peak=%.1f dBFS",
                    (unsigned long long)audioFrames.load(),
                    peak > 0 ? 20.0 * std::log10(peak) : -999.0);
        SS_LOG_INFO("smoke: tags=%llu (video=%llu audio=%llu) 已推送 %llu 字节",
                    (unsigned long long)tags, (unsigned long long)videoPkts,
                    (unsigned long long)audioPkts, (unsigned long long)sentBytes);

        if (meta.h != INVALID_HANDLE_VALUE) {
            char hdr[512];
            std::snprintf(hdr, sizeof(hdr),
                          "format=nv12\nwidth=%d\nheight=%d\nfps=%d\nframes=%llu\n"
                          "desktop_frames=%llu\ncamera_frames=%llu\nempty_ticks=%llu\n"
                          "audio_frames=%llu\naudio_peak_dbfs=%.1f\npts_ms=",
                          opt.width, opt.height, opt.fps, (unsigned long long)written,
                          (unsigned long long)(desktop ? desktop->FrameCount() : 0),
                          (unsigned long long)(camera ? camera->FrameCount() : 0),
                          (unsigned long long)emptyTicks, (unsigned long long)audioFrames.load(),
                          peak > 0 ? 20.0 * std::log10(peak) : -999.0);
            meta.Write(hdr, std::strlen(hdr));
            meta.Write(ptsCsv.data(), ptsCsv.size());
            meta.Write("\n", 1);
        }

        // 退出码语义（§4.9 / README）：产物必须真的产出。
        // 注意 tags 统计的是「已封装」，鉴权被拒时序列头 + metadata 照样有 9 个 tag，
        // 只看 tags 会把「推送 0 字节」判成成功（假绿），所以 RTMP 模式必须看真实发出量。
        const bool produced = (written > 0 || tags > 0);
        const bool pushed = (sender.sentTags.load() > 0 && sender.sentBytes.load() > 0);
        rc = (produced && (!wantRtmp || pushed)) ? 0 : 1;
        if (wantRtmp && !pushed) {
            SS_LOG_ERROR("smoke: RTMP 未真正推送任何数据（已封装 tag=%llu，已推送字节=%llu），判定失败",
                         (unsigned long long)tags, (unsigned long long)sender.sentBytes.load());
        }
    } while (false);

    if (audioRun) {
        audioRun = false;
        if (audioThread.joinable()) audioThread.join();
    }
    SetState(RunState::Stopping);
    if (micTimer.joinable()) micTimer.join();
    SS_LOG_INFO("teardown: 1/5 停发送线程");
    if (strm) {
        sender.Stop();
        SS_LOG_INFO("sender: 已发送 %llu 个 tag / %llu 字节，丢弃 %llu（队列上限 %zu）",
                    (unsigned long long)sender.sentTags.load(),
                    (unsigned long long)sender.sentBytes.load(),
                    (unsigned long long)sender.droppedTags.load(), sender.maxTags);
        strm->Close();
    }
    SS_LOG_INFO("teardown: 2/5 停编码器");
    venc.reset();
    aenc.reset();
    SS_LOG_INFO("teardown: 3/5 停采集");
    // 三路采集互不依赖，并行停止（WGC 的 session/pool 关闭最慢）
    std::thread tDesktop([&] {
        if (desktop) desktop->Stop();
    });
    if (camera) {
        camera->Stop();
        if (camera->Abandoned()) {
            // 采集线程仍在跑：绝不能析构对象，整体泄漏（进程马上退出）。
            // 同时清掉错误回调（它捕获了 RunSmoke 的栈引用），并跳过 MFShutdown——
            // 那个线程可能还在 Media Foundation 里，关掉 MF 会让它踩空。
            camera->SetErrorSink(ErrorSink{});
            skipMfShutdown = true;
            SS_LOG_WARN("teardown: 摄像头线程未退出，泄漏对象并跳过 MFShutdown");
            (void)camera.release();
        }
    }
    if (audio) audio->Stop();
    if (tDesktop.joinable()) tDesktop.join();
    SS_LOG_INFO("teardown: 4/5 关闭 MF");
    out.Close();
    meta.Close();
    pcmFile.Close();
    flv.Close();

    if (!skipMfShutdown) ::MFShutdown();
    SS_LOG_INFO("teardown: 5/5 完成");
    SetState(rc == 0 ? RunState::Idle : RunState::Error);
    return rc;
}

}  // namespace ss
