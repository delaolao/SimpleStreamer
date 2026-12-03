#define _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS 1
#include "ss/gui.h"

#include "ss/config.h"
#include "ss/error.h"
#include "ss/isource.h"
#include "ss/log.h"
#include "ss/smoke.h"
#include "ss/url.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <mfapi.h>
#include <windows.h>
#include <windowsx.h>

#include <algorithm>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "comctl32.lib")

namespace ss {

namespace {

constexpr int IDC_MONITOR = 1001;
constexpr int IDC_CAMERA = 1002;
constexpr int IDC_PIP = 1003;
constexpr int IDC_MIC = 1004;
constexpr int IDC_MIC_ENABLE = 1010;
constexpr int IDC_SYS_ENABLE = 1011;
constexpr int IDC_QUALITY = 1012;
constexpr int IDC_GITHUB = 1013;
constexpr int IDC_MIC_TOGGLE = 1014;
constexpr int IDC_RESOLUTION = 1015;

// 链接样式（comctl32 v6 才有 SysLink，本程序无清单，改用静态文本自己画）
HFONT g_linkFont = nullptr;

constexpr wchar_t kRepoUrl[] = L"https://github.com/delaolao/SimpleStreamer";
constexpr int IDC_URL = 1005;
constexpr int IDC_KEY = 1006;
constexpr int IDC_START = 1007;
constexpr int IDC_STOP = 1008;
constexpr int IDC_STATUS = 1009;

constexpr UINT WM_APP_DEVICES = WM_APP + 1;   // LPARAM = Devices*
constexpr UINT WM_APP_STATE = WM_APP + 2;     // WPARAM = RunState
constexpr UINT WM_APP_ERROR = WM_APP + 3;     // LPARAM = std::wstring*
constexpr UINT WM_APP_DONE = WM_APP + 4;      // WPARAM = exit code, LPARAM = run epoch
constexpr UINT WM_APP_STATS = WM_APP + 5;     // LPARAM = RunStats*
constexpr UINT WM_APP_DEGRADED = WM_APP + 6;  // WPARAM = ErrCode, LPARAM = std::wstring*

struct Devices {
    std::vector<MonitorInfo> monitors;
    std::vector<CameraInfo> cameras;
    std::vector<AudioDevice> mics;
    std::wstring error;
};

Devices g_devices;
AppConfig g_cfg;
HWND g_hwnd = nullptr;
std::atomic<bool> g_cancel{false};
std::thread g_worker;
bool g_running = false;
RunStats g_lastStats;
RunState g_state = RunState::Idle;
bool g_errorShown = false;
std::wstring g_errorStatus;
std::atomic<int> g_micOn{0};   // 0 = 闭麦，1 = 开麦（推流中可切换）
std::vector<HWND> g_groupBoxes;   // 三个分组框，创建后压到最底层
int g_micState = 0;
// 运行轮次：StopStream 是 detach 收尾，旧线程的 WM_APP_DONE 可能晚于新一轮启动才到达，
// 靠这个序号丢弃过期消息，否则会把界面 join 到新一轮的线程上（界面假死）。
int g_runEpoch = 0;
// 可选源降级提示（如「摄像头不可用」），只进状态栏，不改变运行状态
std::wstring g_degradedNote;

// ---- DPI 与字体（清单已声明 PerMonitorV2）----
// 所有坐标一律按 96 DPI 的「逻辑值」书写，由 Sc() 换算成当前监视器的物理像素。
// 以前既无清单也无 DPI API，系统把整窗按缩放比位图拉伸，150% 屏上全部发糊。
UINT g_dpi = 96;
HFONT g_uiFont = nullptr;        // Segoe UI 9pt，按 DPI 缩放

struct LayoutItem {
    HWND h;
    int x, y, w, hgt;   // 96 DPI 逻辑坐标
};
std::vector<LayoutItem> g_layout;

int Sc(int v) { return ::MulDiv(v, (int)g_dpi, 96); }

void MakeUiFont() {
    if (g_uiFont) ::DeleteObject(g_uiFont);
    LOGFONTW lf{};
    lf.lfHeight = -::MulDiv(9, (int)g_dpi, 72);   // 9pt @ 当前 DPI
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lstrcpynW(lf.lfFaceName, L"Segoe UI", LF_FACESIZE);
    g_uiFont = ::CreateFontIndirectW(&lf);

    if (!g_uiFont) {
        g_uiFont = (HFONT)::GetStockObject(DEFAULT_GUI_FONT);
    }
    // 链接用同一字体加下划线
    if (g_linkFont) ::DeleteObject(g_linkFont);
    if (::GetObjectW(g_uiFont, sizeof(lf), &lf) > 0) {
        lf.lfUnderline = TRUE;
        g_linkFont = ::CreateFontIndirectW(&lf);
    }
}

void RelayoutAll() {
    for (const auto& it : g_layout) {
        if (!::IsWindow(it.h)) continue;
        ::SetWindowPos(it.h, nullptr, Sc(it.x), Sc(it.y), Sc(it.w), Sc(it.hgt),
                       SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_uiFont) ::SendMessageW(it.h, WM_SETFONT, (WPARAM)g_uiFont, TRUE);
    }
}

// Win11 观感：窗口圆角。
//
// 关于云母（Mica）：实测不可用，不是参数问题而是机制冲突——
// 云母要把客户区变成玻璃（DwmExtendFrameIntoClientArea 全 -1），
// 而本程序用的是经典 GDI 控件，GDI 的不透明绘制无法与 DWM 玻璃正确合成，
// 结果是文字发灰、分组框标题糊成一片、控件重影。
// 要上云母就得整个界面改成 D2D/DComp 自绘（即换框架），不在本次范围内。
void ApplyWin11Chrome(HWND hwnd) {
    constexpr DWORD kCornerPreference = 33;   // DWMWA_WINDOW_CORNER_PREFERENCE
    constexpr int kRound = 2;                 // DWMWCP_ROUND

    int corner = kRound;
    const HRESULT hr = ::DwmSetWindowAttribute(hwnd, kCornerPreference, &corner, sizeof(corner));
    SS_LOG_INFO("gui: Win11 圆角 %s", SUCCEEDED(hr) ? "ok" : FormatHr(hr).c_str());
}

// ---- 主操作按钮自绘（强调色）----
// 原生 v6 按钮永远是灰白底，无法标出「这一步该点这里」。
// 这里只给「开始推流」做自绘：取系统主题色填充圆角矩形 + 白字，
// 让整个界面只有一个视觉焦点。用的是 GDI+（系统 DLL），不增加打包依赖。
COLORREF AccentColor() {
    DWORD cr = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(::DwmGetColorizationColor(&cr, &opaque))) {
        const COLORREF c = RGB((cr >> 16) & 0xFF, (BYTE)((cr >> 8) & 0xFF), (BYTE)(cr & 0xFF));
        // 极黑/极白的主题色直接当强调色会糊成一片，退回系统高亮色
        const int lum = (GetRValue(c) * 299 + GetGValue(c) * 587 + GetBValue(c) * 114) / 1000;
        if (lum > 24 && lum < 232) return c;
    }
    return ::GetSysColor(COLOR_HIGHLIGHT);
}

void AddRoundRect(Gdiplus::GraphicsPath& path, const RECT& r, float rad) {
    const float x = (float)r.left, y = (float)r.top;
    const float w = (float)(r.right - r.left), h = (float)(r.bottom - r.top);
    const float d = rad * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void DrawPrimaryButton(const DRAWITEMSTRUCT* dis) {
    using namespace Gdiplus;

    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool pressed = (dis->itemState & ODS_SELECTED) != 0;

    // 主按钮墨绿（视觉焦点）；麦克风按钮按状态着色：开麦=蓝，闭麦=红（提醒"正在收音"）
    COLORREF ac = AccentColor();
    const int ctl = ::GetDlgCtrlID(dis->hwndItem);
    if (ctl == IDC_START) {
        ac = RGB(0x1F, 0x5F, 0x3F);            // 墨绿
    } else if (ctl == IDC_MIC_TOGGLE) {
        ac = g_micOn.load() ? RGB(0xB3, 0x26, 0x1E) : RGB(0x2B, 0x57, 0x97);
    }
    BYTE r = GetRValue(ac), g = GetGValue(ac), b = GetBValue(ac);
    if (disabled) {
        r = g = b = 0xC8;   // 禁用态：中性灰
    } else if (pressed) {
        r = (BYTE)(r * 0.86);   // 按下略微压暗，给出点击反馈
        g = (BYTE)(g * 0.86);
        b = (BYTE)(b * 0.86);
    }

    Graphics gfx(dis->hDC);
    gfx.SetSmoothingMode(SmoothingModeAntiAlias);
    gfx.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);

    GraphicsPath path;
    AddRoundRect(path, dis->rcItem, (float)Sc(4));
    SolidBrush fill(Color(255, r, g, b));
    gfx.FillPath(&fill, &path);

    wchar_t text[128] = {};
    ::GetWindowTextW(dis->hwndItem, text, 127);

    Font font(L"Segoe UI", (REAL)Sc(12), FontStyleRegular, UnitPixel);
    StringFormat fmt;
    fmt.SetAlignment(StringAlignmentCenter);
    fmt.SetLineAlignment(StringAlignmentCenter);
    SolidBrush fg(disabled ? Color(255, 0x8A, 0x8A, 0x8A) : Color(255, 255, 255, 255));
    RectF box((REAL)dis->rcItem.left, (REAL)dis->rcItem.top,
              (REAL)(dis->rcItem.right - dis->rcItem.left),
              (REAL)(dis->rcItem.bottom - dis->rcItem.top));
    gfx.DrawString(text, -1, &font, box, &fmt, &fg);
}


void SetStatus(const std::wstring& text) {
    if (g_hwnd) SetWindowTextW(GetDlgItem(g_hwnd, IDC_STATUS), text.c_str());
}

void RefreshStatus() {
    if (!g_hwnd) return;
    std::wstring text = RunStateText(g_state);
    if (g_state == RunState::Error && !g_errorStatus.empty()) text = g_errorStatus;
    if (g_state == RunState::Streaming) {
        const wchar_t* mic = g_lastStats.micState == 2     ? L"麦克风：开"
                             : g_lastStats.micState == 1   ? L"麦克风：打开中"
                             : g_lastStats.micState == 3   ? L"麦克风：打开失败"
                                                           : L"麦克风：关";
        wchar_t buf[224];
        std::swprintf(buf, 224, L"%s · %.1f fps · %u kbps · 丢弃 %llu · %s", text.c_str(),
                      g_lastStats.fps, g_lastStats.kbps,
                      (unsigned long long)g_lastStats.droppedTags, mic);
        text = buf;
        if (!g_degradedNote.empty()) text += L" · " + g_degradedNote;
    }
    SetWindowTextW(GetDlgItem(g_hwnd, IDC_STATUS), text.c_str());
}

void EnableInputs(bool on) {
    for (int id : {IDC_MONITOR, IDC_CAMERA, IDC_PIP, IDC_MIC, IDC_MIC_ENABLE, IDC_SYS_ENABLE,
                   IDC_RESOLUTION,
                   IDC_URL, IDC_KEY, IDC_QUALITY, IDC_START}) {
        EnableWindow(GetDlgItem(g_hwnd, id), on);
    }
    EnableWindow(GetDlgItem(g_hwnd, IDC_STOP), !on);
    // 开麦/闭麦按钮在推流中始终可用（这正是它的用途）
    // 推流中才可切麦克风（未推流时没有意义）
    EnableWindow(GetDlgItem(g_hwnd, IDC_MIC_TOGGLE), !on);
}

// 控件可用性的唯一数据源：一律由 RunState 推导。
// 以前「开始/停止」的翻转散落在 WM_APP_ERROR 和 WM_APP_DONE 里各管一半，
// 摄像头这类可选源出错时会翻回「未推流」的按钮态，而管线其实还在推，
// 于是出现「状态栏推流中、停止键却是灰的」。任何路径都不许再直接调 EnableInputs。
void SyncUiForState(RunState s) {
    const bool busy = (s == RunState::Connecting || s == RunState::Streaming ||
                       s == RunState::Stopping);
    EnableInputs(!busy);
    // 「停止」只在真正进行中可点；Stopping 期间禁用，防止重复点击起第二条管线
    EnableWindow(GetDlgItem(g_hwnd, IDC_STOP),
                 s == RunState::Connecting || s == RunState::Streaming);
}

// 画质档位：码率 × 常用上行带宽
struct QualityPreset {
    const wchar_t* label;
    int kbps;
};
bool Is1080();   // 前置声明（CurQuality 用到）
// 码率档位按"服务端 ABR 输出"反推：源码率需要约为目标档输出的 1.5–2 倍，
// 否则等于压两遍，画质明显下降。（服务端 2026-12-01 起输出三档：
// 1080p/2608k、720p/1308k、480p/508k）
const QualityPreset kQ720[] = {
    {L"流畅（1500 kbps，上行 2 Mbps 以上）", 1500},
    {L"标准（2500 kbps，推荐，上行 4 Mbps 以上）", 2500},
    {L"高清（3500 kbps，上行 6 Mbps 以上）", 3500},
};
const QualityPreset kQ1080[] = {
    {L"流畅（3000 kbps，上行 5 Mbps 以上）", 3000},
    {L"标准（4500 kbps，推荐，上行 8 Mbps 以上）", 4500},
    {L"高清（6000 kbps，上行 12 Mbps 以上）", 6000},
};

// 当前分辨率下可用的档位表（1080p 的 1080p 档输出是 2608k，源需更高）
const QualityPreset* CurQuality(int& count) {
    const bool is1080 = Is1080();
    count = is1080 ? (int)(sizeof(kQ1080) / sizeof(kQ1080[0]))
                   : (int)(sizeof(kQ720) / sizeof(kQ720[0]));
    return is1080 ? kQ1080 : kQ720;
}

int QualityIndexFor(int kbps, const QualityPreset* q, int n) {
    int best = n > 1 ? 1 : 0;
    int bestDiff = 1 << 30;
    for (int i = 0; i < n; ++i) {
        const int d = q[i].kbps > kbps ? q[i].kbps - kbps : kbps - q[i].kbps;
        if (d < bestDiff) {
            bestDiff = d;
            best = i;
        }
    }
    return best;
}

// 分辨率：720p（默认，上行压力小）/ 1080p（更清晰，码率档位自动上调）
bool Is1080() {
    HWND r = GetDlgItem(g_hwnd, IDC_RESOLUTION);
    if (!r) return false;
    const int sel = (int)SendMessageW(r, CB_GETCURSEL, 0, 0);
    const int idx = sel >= 0 ? (int)SendMessageW(r, CB_GETITEMDATA, sel, 0) : 0;
    return idx == 1;
}

void FillResolution() {
    HWND r = GetDlgItem(g_hwnd, IDC_RESOLUTION);
    if (!r) return;
    SendMessageW(r, CB_RESETCONTENT, 0, 0);
    int i0 = (int)SendMessageW(r, CB_ADDSTRING, 0, (LPARAM)L"1280×720");
    SendMessageW(r, CB_SETITEMDATA, i0, (LPARAM)0);
    int i1 = (int)SendMessageW(r, CB_ADDSTRING, 0, (LPARAM)L"1920×1080");
    SendMessageW(r, CB_SETITEMDATA, i1, (LPARAM)1);
    const bool is1080 = g_cfg.video.width >= 1920 || g_cfg.video.height >= 1080;
    SendMessageW(r, CB_SETCURSEL, is1080 ? i1 : i0, 0);
}

void FillQuality(int keepIndex = -1) {
    HWND q = GetDlgItem(g_hwnd, IDC_QUALITY);
    if (!q) return;
    int n = 0;
    const QualityPreset* tbl = CurQuality(n);
    SendMessageW(q, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < n; ++i) {
        const int idx = (int)SendMessageW(q, CB_ADDSTRING, 0, (LPARAM)tbl[i].label);
        SendMessageW(q, CB_SETITEMDATA, idx, (LPARAM)i);
    }
    const int sel = keepIndex >= 0 ? keepIndex
                                   : QualityIndexFor(g_cfg.video.bitrateKbps, tbl, n);
    SendMessageW(q, CB_SETCURSEL, sel, 0);
}

int SelectedKbps() {
    HWND q = GetDlgItem(g_hwnd, IDC_QUALITY);
    int n = 0;
    const QualityPreset* tbl = CurQuality(n);
    if (!q) return tbl[n > 1 ? 1 : 0].kbps;
    const int sel = (int)SendMessageW(q, CB_GETCURSEL, 0, 0);
    if (sel < 0) return tbl[n > 1 ? 1 : 0].kbps;
    const int idx = (int)SendMessageW(q, CB_GETITEMDATA, sel, 0);
    if (idx < 0 || idx >= n) return tbl[n > 1 ? 1 : 0].kbps;
    return tbl[idx].kbps;
}

// 记住下拉里"数据下标"的方式，重新枚举后还能选回原来的设备
int ComboDataSel(int id) {
    HWND h = GetDlgItem(g_hwnd, id);
    if (!h) return -1;
    const int sel = (int)SendMessageW(h, CB_GETCURSEL, 0, 0);
    if (sel < 0) return -1;
    return (int)SendMessageW(h, CB_GETITEMDATA, sel, 0);
}

void ComboSelectData(int id, int data) {
    HWND h = GetDlgItem(g_hwnd, id);
    if (!h || data < 0) return;
    const int n = (int)SendMessageW(h, CB_GETCOUNT, 0, 0);
    for (int i = 0; i < n; ++i) {
        if ((int)SendMessageW(h, CB_GETITEMDATA, i, 0) == data) {
            SendMessageW(h, CB_SETCURSEL, i, 0);
            return;
        }
    }
}

// 显示编号：优先用 Windows 自己的编号（\\.\DISPLAYn），实在解析不出来才用枚举序号
int MonitorNumber(size_t i) {
    if (i >= g_devices.monitors.size()) return (int)i + 1;
    const std::wstring& n = g_devices.monitors[i].deviceName;
    size_t k = n.size();
    while (k > 0 && n[k - 1] >= L'0' && n[k - 1] <= L'9') --k;
    if (k < n.size() && k > 0) {
        const int v = _wtoi(n.c_str() + k);
        if (v > 0 && v < 100) return v;
    }
    return (int)i + 1;
}

// 相对主屏的位置，帮助老师区分"是哪一块"
const wchar_t* RelativePos(const MonitorInfo& m, const MonitorInfo* primary) {
    if (!primary || m.isPrimary) return L"";
    const LONG mx = (m.boundsPx.left + m.boundsPx.right) / 2;
    const LONG px = (primary->boundsPx.left + primary->boundsPx.right) / 2;
    const LONG my = (m.boundsPx.top + m.boundsPx.bottom) / 2;
    const LONG py = (primary->boundsPx.top + primary->boundsPx.bottom) / 2;
    if (mx < px) return L" · 主屏左侧";
    if (mx > px) return L" · 主屏右侧";
    if (my < py) return L" · 主屏上方";
    if (my > py) return L" · 主屏下方";
    return L"";
}

void FillCombos() {
    // 重新枚举会重建列表，先把当前选择记下来（热插拔后不能把用户的选择弄丢）
    const int keepMon = ComboDataSel(IDC_MONITOR);
    const int keepCam = ComboDataSel(IDC_CAMERA);
    const int keepMic = ComboDataSel(IDC_MIC);

    HWND mon = GetDlgItem(g_hwnd, IDC_MONITOR);
    SendMessageW(mon, CB_RESETCONTENT, 0, 0);
    const MonitorInfo* primary = nullptr;
    for (const auto& m : g_devices.monitors) if (m.isPrimary) primary = &m;
    for (size_t i = 0; i < g_devices.monitors.size(); ++i) {
        const auto& m = g_devices.monitors[i];
        wchar_t buf[192];
        std::swprintf(buf, 192, L"屏幕 %d · %d×%d%s", MonitorNumber(i), m.Width(), m.Height(),
                      m.isPrimary ? L" · 主屏" : RelativePos(m, primary));
        int idx = (int)SendMessageW(mon, CB_ADDSTRING, 0, (LPARAM)buf);
        SendMessageW(mon, CB_SETITEMDATA, idx, (LPARAM)i);
    }
    if (g_devices.monitors.empty()) SendMessageW(mon, CB_ADDSTRING, 0, (LPARAM)L"（未找到显示器）");
    if (keepMon >= 0 && keepMon < (int)g_devices.monitors.size()) ComboSelectData(IDC_MONITOR, keepMon);
    else SendMessageW(mon, CB_SETCURSEL, 0, 0);

    HWND cam = GetDlgItem(g_hwnd, IDC_CAMERA);
    SendMessageW(cam, CB_RESETCONTENT, 0, 0);
    int none = (int)SendMessageW(cam, CB_ADDSTRING, 0, (LPARAM)L"不使用摄像头");
    SendMessageW(cam, CB_SETITEMDATA, none, (LPARAM)-1);
    for (size_t i = 0; i < g_devices.cameras.size(); ++i) {
        int idx = (int)SendMessageW(cam, CB_ADDSTRING, 0, (LPARAM)g_devices.cameras[i].name.c_str());
        SendMessageW(cam, CB_SETITEMDATA, idx, (LPARAM)i);
    }
    if (g_devices.cameras.empty()) {
        int e = (int)SendMessageW(cam, CB_ADDSTRING, 0, (LPARAM)L"（未检测到摄像头，插上后会自动刷新）");
        SendMessageW(cam, CB_SETITEMDATA, e, (LPARAM)-1);
        SendMessageW(cam, CB_SETCURSEL, e, 0);
    } else if (keepCam > 0 && keepCam < (int)g_devices.cameras.size()) {
        ComboSelectData(IDC_CAMERA, keepCam);
    } else {
        SendMessageW(cam, CB_SETCURSEL, 1, 0);
    }

    HWND mic = GetDlgItem(g_hwnd, IDC_MIC);
    SendMessageW(mic, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g_devices.mics.size(); ++i) {
        std::wstring label = g_devices.mics[i].name;
        if (g_devices.mics[i].isDefault) label += L"（默认）";
        int idx = (int)SendMessageW(mic, CB_ADDSTRING, 0, (LPARAM)label.c_str());
        SendMessageW(mic, CB_SETITEMDATA, idx, (LPARAM)i);
    }
    if (g_devices.mics.empty()) SendMessageW(mic, CB_ADDSTRING, 0, (LPARAM)L"（未找到麦克风）");
    if (keepMic >= 0 && keepMic < (int)g_devices.mics.size()) ComboSelectData(IDC_MIC, keepMic);
    else SendMessageW(mic, CB_SETCURSEL, 0, 0);

    // 这两个是"是否启用"的开关：只在首次枚举时按配置设一次，刷新时不要覆盖用户操作
    static bool s_firstFill = true;
    if (s_firstFill) {
        s_firstFill = false;
        CheckDlgButton(g_hwnd, IDC_SYS_ENABLE, BST_CHECKED);
        CheckDlgButton(g_hwnd, IDC_MIC_ENABLE,
                       (g_cfg.audio.micEnabled && !g_devices.mics.empty()) ? BST_CHECKED : BST_UNCHECKED);
    }
    EnableWindow(mic, IsDlgButtonChecked(g_hwnd, IDC_MIC_ENABLE) == BST_CHECKED);
}

// ---- 屏幕识别浮层：选中哪个显示器，就在那块屏上闪一下 ----
HWND g_overlay = nullptr;
std::wstring g_overlayText;
constexpr int IDT_OVERLAY = 3;
constexpr int IDT_DEVENUM = 4;

LRESULT CALLBACK OverlayProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            HBRUSH b = CreateSolidBrush(RGB(16, 20, 24));
            FillRect(dc, &rc, b);
            DeleteObject(b);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            const int H = rc.bottom - rc.top;
            HFONT big = CreateFontW(-(H / 3), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                    OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                    DEFAULT_PITCH, L"Segoe UI");
            HFONT smallF = CreateFontW(-(H / 14 > 18 ? H / 14 : 18), 0, 0, 0, FW_NORMAL, FALSE,
                                       FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                                       L"Microsoft YaHei UI");
            RECT rNum = rc;
            rNum.bottom = rc.top + (rc.bottom - rc.top) * 2 / 3;
            HFONT old = (HFONT)SelectObject(dc, big);
            DrawTextW(dc, g_overlayText.c_str(), -1, &rNum, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dc, smallF);
            RECT rTip = rc;
            rTip.top = rNum.bottom;
            DrawTextW(dc, L"用这块屏幕直播", -1, &rTip, DT_CENTER | DT_TOP | DT_SINGLELINE);
            SelectObject(dc, old);
            DeleteObject(big);
            DeleteObject(smallF);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        default:
            break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void FlashMonitorOverlay(int monIdx) {
    if (monIdx < 0 || monIdx >= (int)g_devices.monitors.size()) return;
    const MonitorInfo& m = g_devices.monitors[(size_t)monIdx];
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = OverlayProc;
        wc.hInstance = (HINSTANCE)::GetModuleHandleW(nullptr);
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"SS_MonitorOverlay";
        ::RegisterClassExW(&wc);
        reg = true;
    }
    if (g_overlay) {
        ::DestroyWindow(g_overlay);
        g_overlay = nullptr;
    }
    g_overlayText = std::to_wstring(MonitorNumber((size_t)monIdx));
    g_overlay = ::CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"SS_MonitorOverlay", L"", WS_POPUP, m.boundsPx.left, m.boundsPx.top, m.Width(), m.Height(),
        g_hwnd, nullptr, (HINSTANCE)::GetModuleHandleW(nullptr), nullptr);
    if (!g_overlay) {
        SS_LOG_WARN("overlay: CreateWindow 失败 err=%lu", ::GetLastError());
        return;
    }
    SS_LOG_INFO("overlay: 在屏幕 %d 上显示浮层 rect=(%ld,%ld,%ld,%ld)", MonitorNumber((size_t)monIdx),
                (long)m.boundsPx.left, (long)m.boundsPx.top, (long)m.boundsPx.right,
                (long)m.boundsPx.bottom);
    ::SetLayeredWindowAttributes(g_overlay, 0, 150, LWA_ALPHA);   // 半透明，仍能看出是哪块屏
    ::ShowWindow(g_overlay, SW_SHOWNA);
    ::SetTimer(g_hwnd, IDT_OVERLAY, 1600, nullptr);
}

void EnumerateAsync(HWND hwnd) {
    std::thread([hwnd] {
        auto* d = new Devices();
        HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comInit = SUCCEEDED(hr);
        ::MFStartup(MF_VERSION, MFSTARTUP_FULL);

        if (auto src = CreateWgcDesktopSource()) src->EnumerateMonitors(d->monitors);
        if (auto cam = CreateMfCameraSource()) cam->Enumerate(d->cameras);
        if (auto aud = CreateWasapiAudioSource()) aud->Enumerate(d->mics);

        ::MFShutdown();
        if (comInit) ::CoUninitialize();
        ::PostMessageW(hwnd, WM_APP_DEVICES, 0, (LPARAM)d);
    }).detach();
}

std::wstring GetComboText(int id) {
    HWND h = GetDlgItem(g_hwnd, id);
    int sel = (int)SendMessageW(h, CB_GETCURSEL, 0, 0);
    if (sel < 0) return L"";
    wchar_t buf[512] = {};
    SendMessageW(h, CB_GETLBTEXT, sel, (LPARAM)buf);
    return buf;
}

int GetComboData(int id) {
    HWND h = GetDlgItem(g_hwnd, id);
    int sel = (int)SendMessageW(h, CB_GETCURSEL, 0, 0);
    if (sel < 0) return -1;
    return (int)SendMessageW(h, CB_GETITEMDATA, sel, 0);
}

// 注意：这里用 WM_GETTEXT 直接读，而不是 GetWindowTextLengthW + GetWindowTextW。
// 后者在本项目的实测中出现过"同一控件同一线程返回长度 0"的怪现象，WM_GETTEXT 稳定。
std::wstring GetText(int id) {
    HWND h = GetDlgItem(g_hwnd, id);
    if (!h) return L"";
    wchar_t buf[2048] = {};
    const LRESULT n = SendMessageW(h, WM_GETTEXT, (WPARAM)(sizeof(buf) / sizeof(buf[0]) - 1),
                                   (LPARAM)buf);
    if (n <= 0) return L"";
    return std::wstring(buf, (size_t)n);
}
// 开麦/闭麦：只改开关，不碰管线其它部分（音轨始终存在）
void ToggleMic() {
    if (!g_running) return;
    const int want = g_micOn.load() ? 0 : 1;
    g_micOn = want;
    SetWindowTextW(GetDlgItem(g_hwnd, IDC_MIC_TOGGLE), want ? L"闭麦" : L"开麦");
}

void StartStream(HWND hwnd) {
    SS_LOG_INFO("gui: 点击开始推流");
    if (g_running) return;

    HWND hUrl = GetDlgItem(hwnd, IDC_URL);
    const std::wstring url = Trim(GetText(IDC_URL));
    const std::wstring key = GetText(IDC_KEY);
    SS_LOG_INFO("gui: hwnd=%p g_hwnd=%p hUrl=%p 长度=%zu", (void*)hwnd, (void*)g_hwnd,
                (void*)hUrl, url.size());
    if (url.empty()) {
        MessageBoxW(hwnd, L"请填写推流地址，例如 rtmp://host:1935/live", L"缺少地址",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    RtmpTarget t = ParseRtmpTarget(W2U(url), W2U(key));
    RegisterUrlSecrets(W2U(url), W2U(key));   // 先脱敏再打印 URL
    SS_LOG_INFO("gui: url=%s 解析 ok=%d", W2U(url).c_str(), t.ok ? 1 : 0);
    if (!t.ok) {
        MessageBoxW(hwnd, (L"推流地址无效：" + U2W(t.error)).c_str(), L"地址错误",
                    MB_OK | MB_ICONWARNING);
        return;
    }

    SmokeOptions opt;
    opt.seconds = 0;   // 一直推到停止
    opt.cancel = &g_cancel;
    opt.rtmpUrl = t.target;   // 已拼好的完整地址
    opt.rtmpKey.clear();      // 目标已含密钥时不再拼
    // ParseRtmpTarget 已解析出 app/stream，这里直接用完整 target 作为 url、空 key
    opt.monitorIndex = GetComboData(IDC_MONITOR);
    opt.pip = IsDlgButtonChecked(hwnd, IDC_PIP) == BST_CHECKED;

    const int camSel = GetComboData(IDC_CAMERA);
    if (camSel < 0 || camSel >= (int)g_devices.cameras.size()) {
        opt.useCamera = false;
    } else {
        opt.useCamera = true;
        opt.cameraId = g_devices.cameras[(size_t)camSel].id;
    }

    opt.useSystemAudio = IsDlgButtonChecked(hwnd, IDC_SYS_ENABLE) == BST_CHECKED;
    opt.micOn = &g_micOn;
    opt.micOnAtStart = IsDlgButtonChecked(hwnd, IDC_MIC_ENABLE) == BST_CHECKED;
    g_micOn = opt.micOnAtStart ? 1 : 0;
    SetWindowTextW(GetDlgItem(hwnd, IDC_MIC_TOGGLE), g_micOn.load() ? L"闭麦" : L"开麦");
    // 只要有麦克风设备就建槽（推流中可随时开麦）；复选框只决定"开播时是否已经开着"
    opt.useMic = false;
    if (!g_devices.mics.empty()) {
        opt.useMic = true;
        const int micSel = GetComboData(IDC_MIC);
        if (micSel >= 0 && micSel < (int)g_devices.mics.size())
            opt.micId = g_devices.mics[(size_t)micSel].id;
    }

    opt.videoKbps = SelectedKbps();
    opt.audioKbps = g_cfg.audio.bitrateKbps;
    // 分辨率由界面选择（720p / 1080p），同时写回配置
    g_cfg.video.width = Is1080() ? 1920 : 1280;
    g_cfg.video.height = Is1080() ? 1080 : 720;
    opt.width = g_cfg.video.width;
    opt.height = g_cfg.video.height;
    opt.fps = g_cfg.video.fps;

    opt.onState = [hwnd](RunState s) { ::PostMessageW(hwnd, WM_APP_STATE, (WPARAM)s, 0); };
    opt.onStats = [hwnd](const RunStats& st) {
        auto* copy = new RunStats(st);
        ::PostMessageW(hwnd, WM_APP_STATS, 0, (LPARAM)copy);
    };
    opt.onError = [hwnd](ErrCode c, const std::wstring& d) {
        auto* msg = new std::wstring(d);
        ::PostMessageW(hwnd, WM_APP_ERROR, (WPARAM)c, (LPARAM)msg);
    };
    opt.onDegraded = [hwnd](ErrCode c, const std::wstring& d) {
        // 可选源已恢复：直接清提示，不走错误码查表（-1 是约定值，查表会落到 E500）
        if ((int)c == -1) {
            g_degradedNote.clear();
            SS_LOG_INFO("gui: 可选源已恢复，清除降级提示");
            RefreshStatus();
            return;
        }
        SS_LOG_WARN("gui: 可选源降级 code=%d", (int)c);
        auto* msg = new std::wstring(d);
        ::PostMessageW(hwnd, WM_APP_DEGRADED, (WPARAM)c, (LPARAM)msg);
    };

    g_cancel = false;
    g_running = true;
    const int epoch = ++g_runEpoch;
    g_errorShown = false;      // 「同一次推流只弹一次窗」按轮次重置
    g_errorStatus.clear();
    g_degradedNote.clear();
    g_state = RunState::Connecting;
    SyncUiForState(g_state);
    SetStatus(L"连接中…");

    SS_LOG_INFO("gui: 启动管线线程 epoch=%d", epoch);
    g_worker = std::thread([hwnd, opt, epoch] {
        int rc = RunSmoke(opt);
        ::PostMessageW(hwnd, WM_APP_DONE, (WPARAM)rc, (LPARAM)epoch);
    });
}

void StopStream(bool wait) {
    if (!g_running) return;
    g_cancel = true;
    SetStatus(L"正在停止…");
    // 不 detach：detach 后旧管线仍在跑，与下一轮共用设备会互相踩；
    // 交给 worker 自己收尾，WM_APP_DONE 里按 epoch 校验后再 join。
    (void)wait;
    g_running = false;
}

void SaveCfgNow() {
    std::wstring err;
    g_cfg.stream.url = W2U(Trim(GetText(IDC_URL)));
    g_cfg.stream.key = W2U(Trim(GetText(IDC_KEY)));
    g_cfg.video.pipEnabled = IsDlgButtonChecked(g_hwnd, IDC_PIP) == BST_CHECKED;
    g_cfg.video.bitrateKbps = SelectedKbps();
    g_cfg.video.width = Is1080() ? 1920 : 1280;
    g_cfg.video.height = Is1080() ? 1080 : 720;
    g_cfg.audio.micEnabled = IsDlgButtonChecked(g_hwnd, IDC_MIC_ENABLE) == BST_CHECKED;
    SaveConfig(JoinPath(ExeDir(), L"config.ini"), g_cfg, err);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_hwnd = hwnd;
            g_dpi = ::GetDpiForWindow(hwnd);
            if (g_dpi == 0) g_dpi = 96;
            MakeUiFont();
            HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);

            // 坐标写 96 DPI 逻辑值，Sc() 换算成物理像素；登记到 g_layout 供换 DPI 时重排
            auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y,
                          int w, int h, int id) {
                HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         Sc(x), Sc(y), Sc(w), Sc(h), hwnd, (HMENU)(INT_PTR)id,
                                         inst, nullptr);
                if (c) {
                    SendMessageW(c, WM_SETFONT, (WPARAM)g_uiFont, TRUE);
                    g_layout.push_back({c, x, y, w, h});
                }
                return c;
            };

            // ---- 布局 ----
            // 统一栅格：容器左边距 16、容器内左边距 36、标签列宽 64、控件列 x=108、行距 34。
            // 控件高度比原来放大一档（编辑框 26、按钮 30），v6 主题下更好点。
            const int kColX = 108;   // 控件列
            const int kColW = 452;   // 控件宽
            const int kLblX = 36;    // 标签列

            g_groupBoxes.push_back(mk(L"BUTTON", L"画面", BS_GROUPBOX, 16, 12, 568, 132, 0));
            mk(L"STATIC", L"显示器", SS_LEFT, kLblX, 44, 64, 22, 0);
            mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, kColX, 42, kColW, 200, IDC_MONITOR);
            mk(L"STATIC", L"摄像头", SS_LEFT, kLblX, 78, 64, 22, 0);
            mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, kColX, 76, kColW, 200, IDC_CAMERA);
            mk(L"BUTTON", L"画中画（右下角）", BS_AUTOCHECKBOX, kColX, 108, 260, 24, IDC_PIP);
            mk(L"STATIC", L"分辨率", SS_LEFT, 384, 110, 56, 22, 0);
            mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 442, 108, 118, 160,
               IDC_RESOLUTION);
            CheckDlgButton(hwnd, IDC_PIP, g_cfg.video.pipEnabled ? BST_CHECKED : BST_UNCHECKED);

            g_groupBoxes.push_back(mk(L"BUTTON", L"声音（可同时勾选，两路会混音）", BS_GROUPBOX, 16, 152, 568, 108, 0));
            mk(L"BUTTON", L"麦克风", BS_AUTOCHECKBOX, kLblX, 180, 76, 24, IDC_MIC_ENABLE);
            mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 116, 178, 372, 200, IDC_MIC);
            mk(L"BUTTON", L"系统声音（电脑正在播放的音频）", BS_AUTOCHECKBOX, kLblX, 214, 420, 24,
               IDC_SYS_ENABLE);
            mk(L"BUTTON", L"开麦", BS_OWNERDRAW, 496, 211, 88, 30, IDC_MIC_TOGGLE);

            g_groupBoxes.push_back(mk(L"BUTTON", L"推流", BS_GROUPBOX, 16, 268, 568, 164, 0));
            mk(L"STATIC", L"地址", SS_LEFT, kLblX, 298, 64, 22, 0);
            mk(L"EDIT", U2W(g_cfg.stream.url).c_str(), ES_AUTOHSCROLL, kColX, 296, kColW, 26, IDC_URL);
            mk(L"STATIC", L"密钥", SS_LEFT, kLblX, 332, 64, 22, 0);
            mk(L"EDIT", U2W(g_cfg.stream.key).c_str(), ES_AUTOHSCROLL | ES_PASSWORD, kColX, 330,
               kColW, 26, IDC_KEY);
            mk(L"STATIC", L"画质", SS_LEFT, kLblX, 366, 64, 22, 0);
            mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, kColX, 364, kColW, 200, IDC_QUALITY);
            // 主操作用自绘强调色按钮（界面上唯一的视觉焦点），次操作保持原生样式
            mk(L"BUTTON", L"开始推流", BS_OWNERDRAW, kColX, 396, 130, 30, IDC_START);
            mk(L"BUTTON", L"停止", BS_PUSHBUTTON, 248, 396, 96, 30, IDC_STOP);
            EnableWindow(GetDlgItem(hwnd, IDC_STOP), FALSE);

            mk(L"STATIC", L"正在枚举设备…", SS_LEFT | SS_CENTERIMAGE, 16, 444, 462, 26, IDC_STATUS);
            // 分组框必须在所有控件之下：否则它重绘时会盖住叠在上面的按钮
            for (HWND g : g_groupBoxes)
                ::SetWindowPos(g, HWND_BOTTOM, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            HWND link = mk(L"STATIC", L"GitHub 仓库", SS_NOTIFY | SS_CENTERIMAGE,
                         486, 446, 106, 22, IDC_GITHUB);
            if (link && g_linkFont) SendMessageW(link, WM_SETFONT, (WPARAM)g_linkFont, TRUE);
            FillResolution();
            FillQuality();
            EnumerateAsync(hwnd);
            return 0;
        }
        case WM_APP_DEVICES: {
            auto* d = (Devices*)lp;
            if (d) {
                g_devices = std::move(*d);
                delete d;
                SS_LOG_INFO("devices: 显示器 %zu / 摄像头 %zu / 麦克风 %zu",
                            g_devices.monitors.size(), g_devices.cameras.size(),
                            g_devices.mics.size());
                HWND q = GetDlgItem(hwnd, IDC_QUALITY);
                const bool firstFill = !q || SendMessageW(q, CB_GETCOUNT, 0, 0) == 0;
                FillCombos();
                if (firstFill) FillQuality();   // 热插拔刷新时不要改动用户选的画质档
                if (!g_running) SetStatus(L"未推流");
            }
            return 0;
        }
        case WM_APP_STATE: {
            g_state = (RunState)wp;
            SyncUiForState(g_state);
            RefreshStatus();
            return 0;
        }
        case WM_APP_STATS: {
            auto* st = (RunStats*)lp;
            if (st) {
                g_lastStats = *st;
                delete st;
                if (g_state == RunState::Streaming) RefreshStatus();
            }
            return 0;
        }
        case WM_APP_ERROR: {
            auto* tech = (std::wstring*)lp;
            const ErrCode code = (ErrCode)wp;
            if ((int)code == -1) {   // 约定：可选源已恢复，清掉降级提示
                g_degradedNote.clear();
                SS_LOG_INFO("gui: 可选源已恢复，清除降级提示");
                RefreshStatus();
                delete tech;
                return 0;
            }
            const ErrMessage m = ErrMessageOf(code);
            g_state = RunState::Error;
            g_errorStatus = std::wstring(m.title) + L"（" + ErrName(code) + L"）";
            SetWindowTextW(GetDlgItem(g_hwnd, IDC_STATUS), g_errorStatus.c_str());

            // 同一次推流只弹一次窗，避免错误刷屏把界面卡住
            if (!g_errorShown) {
                g_errorShown = true;
                std::wstring body = m.detail;
                if (tech && !tech->empty()) {
                    body += L"\n\n";
                    body += m.advice;
                    body += L"\n\n（技术信息：" + *tech + L"）";
                } else {
                    body += L"\n\n";
                    body += m.advice;
                }
                std::wstring caption = std::wstring(m.title) + L" — " + ErrName(code);
                MessageBoxW(g_hwnd, body.c_str(), caption.c_str(), MB_OK | MB_ICONWARNING);
            }
            delete tech;
            // 这里不再动按钮：致命错误之后管线会退出并补一条 WM_APP_DONE，
            // 由 SyncUiForState 统一收尾。此处抢先 EnableInputs(true) 会在
            // 「管线其实还在跑」时把停止键点灰。
            return 0;
        }
        case WM_APP_DEGRADED: {
            auto* tech = (std::wstring*)lp;
            const ErrCode code = (ErrCode)wp;
            const ErrMessage m = ErrMessageOf(code);
            g_degradedNote = std::wstring(m.title) + L"（" + ErrName(code) + L"）";
            SS_LOG_WARN("gui: 可选源降级 %s: %s", W2U(ErrName(code)).c_str(),
                        tech ? W2U(*tech).c_str() : "");
            delete tech;
            // 不弹窗、不改 g_state、不动按钮：推流继续进行
            RefreshStatus();
            return 0;
        }
        case WM_APP_DONE: {
            const int epoch = (int)lp;
            if (epoch != g_runEpoch) {
                // 上一轮遗留的收尾消息：绝不能 join，否则会把新一轮的线程 join 死
                SS_LOG_WARN("gui: 忽略过期 WM_APP_DONE(epoch=%d, 当前=%d)", epoch, g_runEpoch);
                return 0;
            }
            if (g_worker.joinable()) g_worker.join();
            g_running = false;
            g_state = (wp == 0) ? RunState::Idle : RunState::Error;
            SyncUiForState(g_state);
            RefreshStatus();
            return 0;
        }
        case WM_ERASEBKGND: {
            RECT rc{};
            ::GetClientRect(hwnd, &rc);
            ::FillRect((HDC)wp, &rc, ::GetSysColorBrush(COLOR_BTNFACE));
            return 1;
        }
        case WM_DPICHANGED: {
            // PerMonitorV2：拖到不同缩放的显示器时，按新 DPI 重排并采用系统建议的窗口尺寸
            g_dpi = HIWORD(wp);
            if (g_dpi == 0) g_dpi = 96;
            MakeUiFont();
            RelayoutAll();
            if (const RECT* r = (const RECT*)lp) {
                ::SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left,
                               r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            SS_LOG_INFO("gui: DPI 变为 %u", (unsigned)g_dpi);
            return 0;
        }
        case WM_DRAWITEM: {
            const DRAWITEMSTRUCT* dis = (const DRAWITEMSTRUCT*)lp;
            if (dis && (dis->CtlID == IDC_START || dis->CtlID == IDC_MIC_TOGGLE)) {
                DrawPrimaryButton(dis);
                return TRUE;
            }
            break;
        }
        case WM_CTLCOLORSTATIC: {
            HWND child = (HWND)lp;
            const bool isLink = (::GetDlgCtrlID(child) == IDC_GITHUB);
            if (isLink) {
                ::SetTextColor((HDC)wp, RGB(0x0B, 0x5C, 0xD5));
                ::SetBkMode((HDC)wp, TRANSPARENT);
            }
            return (LRESULT)::GetSysColorBrush(COLOR_BTNFACE);
        }
        case WM_HOTKEY: {
            if (wp == 1) ToggleMic();   // Ctrl+Alt+M
            return 0;
        }
        case WM_SETCURSOR: {
            if (LOWORD(lp) == HTCLIENT && ::GetDlgCtrlID((HWND)wp) == IDC_GITHUB) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        }
        case WM_NOTIFY: {
            const NMHDR* hdr = (const NMHDR*)lp;
            if (hdr && hdr->idFrom == IDC_GITHUB &&
                (hdr->code == NM_CLICK || hdr->code == NM_RETURN)) {
                const NMLINK* link = (const NMLINK*)lp;
                const wchar_t* url =
                    (link->item.szUrl[0]) ? link->item.szUrl : kRepoUrl;
                ::ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
            }
            return 0;
        }
        case WM_DEVICECHANGE: {
            // 插拔摄像头/麦克风：Windows 会给所有顶层窗口发 DBT_DEVNODES_CHANGED。
            // 去抖 700ms 再重新枚举——一次插拔会连发好几条。
            if (wp == 0x0007 /*DBT_DEVNODES_CHANGED*/ && !g_running) {
                ::SetTimer(hwnd, IDT_DEVENUM, 700, nullptr);
            }
            return TRUE;
        }
        case WM_TIMER: {
            if (wp == IDT_DEVENUM) {
                ::KillTimer(hwnd, IDT_DEVENUM);
                if (!g_running) EnumerateAsync(hwnd);
                return 0;
            }
            if (wp == IDT_OVERLAY) {
                ::KillTimer(hwnd, IDT_OVERLAY);
                if (g_overlay) {
                    ::DestroyWindow(g_overlay);
                    g_overlay = nullptr;
                }
                return 0;
            }
            break;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == IDC_MIC_TOGGLE && HIWORD(wp) == BN_CLICKED) {
                ToggleMic();
            } else if (id == IDC_MONITOR && HIWORD(wp) == CBN_SELCHANGE) {
                // 选中哪块屏，就在那块屏上闪一下编号，避免"显示器 2 到底是哪块"
                FlashMonitorOverlay(ComboDataSel(IDC_MONITOR));
            } else if (id == IDC_RESOLUTION && HIWORD(wp) == CBN_SELCHANGE) {
                // 切分辨率时保持"流畅/标准/高清"同一档，只换对应码率
                HWND q = GetDlgItem(hwnd, IDC_QUALITY);
                const int keep = q ? (int)SendMessageW(q, CB_GETCURSEL, 0, 0) : -1;
                FillQuality(keep);
            } else if (id == IDC_GITHUB && HIWORD(wp) == STN_CLICKED) {
                ::ShellExecuteW(nullptr, L"open", kRepoUrl, nullptr, nullptr, SW_SHOWNORMAL);
            } else if (id == IDC_MIC_ENABLE && HIWORD(wp) == BN_CLICKED) {
                EnableWindow(GetDlgItem(hwnd, IDC_MIC),
                             IsDlgButtonChecked(hwnd, IDC_MIC_ENABLE) == BST_CHECKED);
            } else if (id == IDC_START && HIWORD(wp) == BN_CLICKED) StartStream(hwnd);
            else if (id == IDC_STOP && HIWORD(wp) == BN_CLICKED) {
                if (g_state == RunState::Stopping) return 0;   // 防重入
                g_state = RunState::Stopping;
                SyncUiForState(g_state);   // 停止键自身先变灰，避免连点
                StopStream(false);
                // 由 WM_APP_DONE 收尾
            }
            return 0;
        }
        case WM_CLOSE: {
            if (g_running) {
                const int r = MessageBoxW(hwnd, L"正在推流，关闭窗口会停止推流并退出。继续吗？",
                                          L"确认关闭", MB_YESNO | MB_ICONQUESTION);
                if (r != IDYES) return 0;
                g_cancel = true;
                if (g_worker.joinable()) g_worker.join();
                g_running = false;
            }
            SaveCfgNow();
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int RunGui(HINSTANCE hInst, const std::wstring& autoUrl, const std::wstring& autoKey) {
    ::OleInitialize(nullptr);
    // GDI+ 只用于自绘主按钮的圆角抗锯齿（系统 DLL，无打包依赖）
    ULONG_PTR gdiplusToken = 0;
    {
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&gdiplusToken, &input, nullptr) != Gdiplus::Ok) {
            gdiplusToken = 0;
        }
    }
    Logger::Get().Init(ExeDir(), LogLevel::Info);
    SS_LOG_INFO("gui: 启动 " SS_VERSION_STRING);
    ConfigLoadResult loaded = LoadConfig(JoinPath(ExeDir(), L"config.ini"));
    g_cfg = loaded.cfg;

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    // 还没有窗口，先用主显示器 DPI 估算字体；WM_CREATE 里会按窗口实际 DPI 重建
    g_dpi = ::GetDpiForSystem();
    if (g_dpi == 0) g_dpi = 96;
    MakeUiFont();

    // 应用图标：从 exe 资源取（16/24/32 是去掉文字的简化版，见 resources/app.rc）
    HICON appIcon = (HICON)::LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0,
                                      LR_DEFAULTSIZE | LR_SHARED);
    HICON appIconSm = (HICON)::LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                       GetSystemMetrics(SM_CXSMICON),
                                       GetSystemMetrics(SM_CYSMICON), LR_SHARED);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // 背景刷留空：背景统一在 WM_ERASEBKGND 里自绘，避免与主题刷子冲突
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"SimpleStreamerWnd";
    wc.hIcon = appIcon ? appIcon : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = appIconSm ? appIconSm : nullptr;
    if (!RegisterClassExW(&wc)) return 1;

    RECT rc{0, 0, Sc(600), Sc(480)};
    AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"SimpleStreamer  " SS_VERSION_STRING,
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                                rc.bottom - rc.top, nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;

    ApplyWin11Chrome(hwnd);

    if (appIcon) ::SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)appIcon);
    if (appIconSm) ::SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)appIconSm);

    // 全局热键：Ctrl+Alt+M 开麦/闭麦（老师全屏放 PPT 时不用切窗口）
    ::RegisterHotKey(hwnd, 1, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'M');

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    // 测试钩子：进程内填好地址与密钥并自动开始（避免跨进程 SetWindowText 的干扰）
    if (!autoUrl.empty()) {
        SetWindowTextW(GetDlgItem(hwnd, IDC_URL), autoUrl.c_str());
        SetWindowTextW(GetDlgItem(hwnd, IDC_KEY), autoKey.c_str());
        PostMessageW(hwnd, WM_COMMAND, (WPARAM)IDC_START, 0);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (g_worker.joinable()) {
        g_cancel = true;
        g_worker.join();
    }
    if (gdiplusToken) Gdiplus::GdiplusShutdown(gdiplusToken);
    OleUninitialize();
    return 0;
}

}  // namespace ss
