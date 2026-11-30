# 更新记录

## 未发布 — 静音音轨兜底（2026-11-30）

**现象**：麦克风不可用时客户端推纯视频流，Owncast 的转码器立刻失败，5 秒后推流者被断开，
客户端只看到 `E302 推流中断`，看起来像网络问题。

**根因**（服务端 ffmpeg 日志）：

```
[hls @ ...] Unable to map stream at a:0
[out#0/hls @ ...] Could not write header (incorrect codec parameters ?): Invalid argument
```

Owncast 的转码命令里有 `-map a:0`，纯视频流没有音频轨，ffmpeg 直接放弃，于是断开推流者。

**修复**：没有可用麦克风/系统声音时，自动补一条**静音音轨**（48kHz/立体声，按实时节奏生成）。
服务器端看到的就是正常的音视频流。`--no-audio` 仍然可以显式关闭音轨（仅诊断用，会让这类服务器失败）。

**验证**：对本机 Owncast 测试服务器，`--no-mic` 强制走静音兜底，推 20 秒——
599 视频帧 + 965 音频帧、0 丢弃、服务器 `online=True`、HLS 为 `1280x720`、
start.log 里连接与断开都正常、无任何 ffmpeg 报错。

### 顺带修复

- `tools/rtmp_sniff.py` 之前把整条消息当一块发送：`connect` 的 `_result` 约 130 字节，
  超过 RTMP 默认块大小 128，严格解析的客户端会错位（表现为「connect 未收到 _result」）。
  现在按块大小正确分块、握手后声明 `SetChunkSize=4096`，并补齐 `releaseStream`/`FCPublish`
  等命令的应答——它重新可以作为推流回归的目标服务器。


## v0.5.3 — RTMP 发布序列与 Twitch 兼容（2026-11-29）

**实测已能推流到 Twitch**（浏览器端确认画面正常）。体积 581 KB，仍零第三方依赖。

推流到 Twitch 时 `connect` 成功、`createStream` 成功，但 `publish` 永远等不到
`NetStream.Publish.Start`，5 秒后报 E301。同机同参数用 ffmpeg 推同一地址同一密钥正常，
MediaMTX（宽松服务器）也正常——问题出在**发布序列与响应解析**。

- **补上 FMS 发布序列**：`Publish()` 现在先发 `releaseStream` → `FCPublish` 再
  `createStream` → `publish`。方案 §4.7 一直这么写，但代码此前漏了前两步。
  SRS / nginx-rtmp / MediaMTX / ffmpeg 会忽略它们（已回归验证），
  Twitch 这类 FMS 系接入端依赖这两步完成发布登记。
- **修 `createStream` 流 ID 解析**：标准 `_result` 有 4 个顶层值
  （`_result`/事务号/`null`/流 ID），旧代码只解 3 个，第 3 个拿到的是 `null`，
  **流 ID 从来没被解析到**，靠「失败则默认 1」侥幸工作。遇到分配非 1 的服务器时
  `publish` 会发到错误的 message stream 上，表现同样是「永远收不到 Publish.Start」。
  现在按事务号匹配并跳过命令对象取流 ID，日志里能看到 `createStream -> id=N`。
- **命令事务号规范化**：`connect`=1、`releaseStream`=2、`FCPublish`=3、
  `createStream`=4、`publish`=5，不再靠响应先后顺序猜。
- **E301 不再一律甩锅密钥**：publish 超时后区分两种情况——
  服务器明确拒绝（带 `onStatus` code/description）还是压根没回应；
  后者会连同当前 streamId 一起写进日志。用户文案也从
  「服务器拒绝推流 / 密钥不对」改为「服务器没有确认推流」，建议里补了
  「都确认无误时把 app.log 最后几行发给技术支持」。
- 新增日志：`已发送 releaseStream / FCPublish`、`发送 publish stream=… streamId=…`。

> 顺带确认：`tools/rtmp_sniff.py` **不能**当作推流回归的目标服务器——
> 它只在与客户端对答 `connect` 后就不再响应（原版脚本即可复现，与本次改动无关）。
> 它仍是有效的抓包诊断工具。回归请用 MediaMTX 或 `ffmpeg -listen 1`。

## v0.5.2 — 界面观感与稳定性修复（2026-11-28）

首个「观感可用」的版本：界面从典型 Win32 工程化外观拉到 Win11 原生风格，
同时修掉三个会导致课程中断的真实缺陷。体积 577 KB（+6.7 KB），仍然零第三方依赖。

### 界面观感（不改框架、不增依赖，+6.7 KB）

- **根因是 DPI 不感知**：程序既无清单也无 DPI API，在 150% 缩放的屏幕上被系统按缩放比
  **位图拉伸**，全窗文字发糊；还顺带把 3840×2160 的显示器错报成 2560×1440（虚拟化坐标）。
  新增 `resources/app.manifest` 声明 **PerMonitorV2**，并给 `gui.cpp` 加了一套 DPI 缩放
  （坐标写 96 DPI 逻辑值，`Sc()` 换算；`WM_DPICHANGED` 时重建字体并重排控件）。
- **comctl32 v6**：清单同时请求 v6 视觉样式，控件从 v5.82 的 Win95 直角外观变成 Win11 原生主题
  （圆角输入框、矢量下拉箭头、现代复选框）。之前 README 里"不敢用 SysLink"的历史包袱也随之解除。
- **字体**：`DEFAULT_GUI_FONT` → **Segoe UI 9pt**（按 DPI 缩放），链接字体同源加下划线。
- **窗口圆角**：`DwmSetWindowAttribute(DWMWA_WINDOW_CORNER_PREFERENCE)`，Win11 生效、Win10 安静忽略。
- **主按钮自绘**：给「开始推流」做 BS_OWNERDRAW + GDI+ 圆角填充，取系统主题色
  （`DwmGetColorizationColor`）作强调色、白字，禁用时转中性灰——界面上只有一个视觉焦点。
  次操作「停止」保持原生样式。
- **布局重排**：统一栅格（容器边距 16 / 内边距 36 / 标签列 64 / 控件列 108、行距 34），
  控件高度放大一档（编辑框 26、按钮 30），窗口 560×432 → 600×480，状态栏去掉凹陷边框。
- **文档截图更新**：`docs/images/m4-gui.png` 与 `m4-error-dialog.png` 换成当前界面的实拍图
  （地址栏用示例值 `rtmp://live.example.com/live`，不含真实推流密钥），
  `测试报告.md` 已注明截图更新日期与本节的原始测试数据不受影响。
- **README 体积声明对齐实测**：exe 约 0.6 MB（591 KB）、压缩包约 0.3 MB（310 KB）。

> **云母（Mica）实测不可用**，不是参数问题而是机制冲突：云母要求把客户区变成玻璃
> （`DwmExtendFrameIntoClientArea` 全 -1），而本程序是经典 GDI 控件，GDI 的不透明绘制
> 无法与 DWM 玻璃正确合成——实测结果是文字发灰、分组框标题糊成一片、控件重影。
> 想要云母必须把整个界面改成 D2D/DComp 自绘（即换框架）。这一点是选型的硬约束，
> 已记录备查。
>
> 清单接入方式：不能直接写进 `.rc`（链器已自动 `/MANIFEST:EMBED` 一份，会报
> `CVT1100 资源重复: MANIFEST`），改用 `CMakeLists.txt` 的 `/MANIFESTINPUT` 合并。

### 界面状态机（摄像头被占用时「停止」键变灰）

- **控件可用性改为单一数据源**：新增 `SyncUiForState()`，按钮一律由 `RunState` 推导。
  原来 `WM_APP_ERROR` 无条件 `EnableInputs(true)`（停止键被点灰），而 `WM_APP_STATE`
  回到 `Streaming` 时不再校正，于是出现「状态栏推流中、停止键却是灰的」。
  实测复现：摄像头被 ffmpeg 独占 → E101 降级 → 仍在推流；修复前停止键 `enabled=False`，
  修复后 `enabled=True`。
- **可选源与致命错误分流**：`SmokeOptions` 新增 `onDegraded`。摄像头/麦克风/系统声音失效
  只进状态栏提示（如「打不开摄像头（E101）」）并继续推流，不再把界面判死；
  桌面采集、编码器、RTMP 才走 `onError`。
- **「停止」防重入**：`Stopping` 期间禁用停止键，避免连点起第二条管线。
- **过期 `WM_APP_DONE` 不再 join 到新一轮**：新增 `g_runEpoch`。`StopStream` 是 detach 收尾，
  旧线程的 DONE 可能晚于新一轮启动才到达，原代码会 `join()` 到**新**线程，把界面卡死到
  新推流结束。实测命中：`忽略过期 WM_APP_DONE(epoch=2, 当前=3)`，发生在新一轮启动后 51 ms。
- **错误弹窗按轮次重置**：`g_errorShown` 从不复位，实际是「整个进程只弹一次」，
  第二次推流出错不再有任何提示；改为每次开始推流时复位（符合「同一次推流只弹一次」）。

### 摄像头设备释放

- **读帧失败后释放 `IMFSourceReader`**：原来报完 E101 直接 `break`，设备句柄留到整条管线结束，
  本进程一直占着摄像头，用户即使关掉占用方也无法恢复（实测关掉 Chrome 后仍报
  `Could not RenderStream`）。现在失败即释放，并把 `ENDOFSTREAM` 按 E104「画面已冻结」上报。

### 其他

- **`--smoke` 失败时退出码假绿**：判定写成 `rc = (written > 0 || tags > 0) ? 0 : 1`，
  而 `tags` 统计的是「已封装」的 tag——鉴权被拒时序列头 + metadata 照样产生 9 个 tag，
  于是「推送 0 字节」被判成成功。现改为 RTMP 模式必须 `sentTags > 0 && sentBytes > 0`
  才返回 0，否则返回 1 并记一条 ERROR。README 把退出码作为自动化判据，这个假绿会让
  CI 和人工排障都失去意义。
- **`build.ps1` 补 UTF-8 BOM**：脚本原本是无 BOM 的 UTF-8，中文注释在非 UTF-8 代码页
  （如 ACP=1252/936）的 Windows PowerShell 5.1 下被按 ANSI 解析，`build.bat` 直接语法报错、
  一行都编不了。`pack.ps1` / `verify-deps.ps1` 本来就有 BOM，属遗漏。
- **`MinUpdateInterval` 改为编译期能力探测**：该成员属于 `IGraphicsCaptureSession3`，
  只有 SDK 10.0.26100+ 才投影出来；在 SDK 10.0.22621 上编译直接 `C2039`。
  改为 `HasMinUpdateInterval` + 模板内 `if constexpr` 探测（非模板上下文的 `if constexpr`
  仍会做语义检查，所以调用必须落在模板函数里）。老 SDK 上自动跳过，帧率下限由 CFR 整形器保证。
- **README 修正**：SDK 要求由「必须 26100+」改为「22621+ 可构建，26100+ 推荐」，
  并补上 `verify-deps.ps1` 遗漏的必填参数 `-Exe`。


## v0.5.1 — 图标与项目链接（2026-11-27）

- **应用图标**：采用项目自有「播放按钮」标识，生成 9 档多尺寸 ICO 内嵌进 exe。
  16/20/24/32 像素用去掉 DLEU 字样的简化版，40 以上保留完整 logo；源图原本是白色实底，
  已从边缘泛洪抠成透明，深色任务栏下不再是白方块。
- **窗口与任务栏图标**：标题栏、任务栏、Alt-Tab 均显示新图标。
- **版本信息**：exe 内嵌 VERSIONINFO（0.5.1.0），资源管理器「属性 → 详细信息」可查。
- **GitHub 链接**：界面右下角新增「GitHub 仓库」，点击用默认浏览器打开本仓库。

> 实现说明：`SysLink` 控件需要 comctl32 v6，本程序没有应用清单（会退化到 v5.82），
> 所以链接改用带下划线的静态文本自绘 + 手型光标 + `ShellExecuteW`，不引入清单依赖。


## v0.5.0 — 首个可用版本（2026-11-27）

### 能用什么

- **图形界面**：单窗口，显示器 / 摄像头 / 画中画 / 声音来源 / 地址 / 密钥 / 画质 / 开始 / 停止 / 状态栏
- **两路声音可同时采集**：麦克风 + 系统声音，实时混音（等权相加，带饱和钳位）
- **实时指标**：状态栏显示 fps / 实际发送码率 / 丢弃数，老师自己就能判断该不该降档
- **画质三档**：流畅 800 / 标准 1200 / 高清 1500 kbps，与 `config.ini` 双向联动
- **三段式错误提示**：出了什么事 / 为什么 / 现在怎么办，技术细节单列；同一次推流只弹一次
- **硬件编码器优先**：Intel QSV / NVENC / AMF，DXGI 感知时走零拷贝；不可用自动退回软件编码器
- **绿色免安装**：单 exe 约 0.5 MB，压缩包 0.24 MB，静态链接 CRT，只用系统 DLL

### 实测数据

| 项目 | 结果 |
|:---|:---|
| 720p30 推流 | 53993 / 54000 帧 = 29.996 fps（30 分钟连续） |
| 网络丢弃 | 0 |
| 内存 | 30 分钟 141 → 168 MB 工作集，纹理池零增长 |
| 停止耗时 | 2.2 秒 |
| 冷启动可操作 | 约 1–2 秒（设备异步枚举） |
| L0 自检 | 75 / 75 |
| 依赖 | 42 个导入，全部系统组件 |

### 开发中修掉的关键缺陷

按发现顺序，每一条都是实测暴露、定位、修复、复测的：

1. **RTMP 分块大小被对端覆盖** —— `m_chunkSize` 一个变量同时管收发，服务端声明 65536 后我们按 65536 发、服务端仍按 4096 读，从第一个大消息（关键帧）起整个流分块错位。服务端日志表现为「收到 18.6 MB，只解析出 2465 字节」。
2. **关键帧不带 SPS/PPS** —— 只在流开头发一次 AVC 序列头，晚于推流者启动的解码端（如 Owncast 的 ffmpeg）读不出分辨率直接放弃。改为每个关键帧前内联 SPS/PPS（等价 x264 的 `repeat_headers`）。
3. **发送线程吞吐被定时器粒度钉死** —— 每个 tag 前一次 `select(1ms)`，Windows 定时器粒度 15.6ms，吞吐卡在 66 tag/s，而生产者需要 77/s。改用 `ioctlsocket(FIONREAD)` 零成本门控。
4. **纹理池引用计数差一** —— D3D 的 `AddRef` 返回加一后的计数，判断写成 `==1` 导致每帧新建一张纹理，3 分钟涨到 7.5 GB。改为 `==2`。
5. **编码线程被饿** —— 未提优先级，机器忙时被调度走，输入队列填满丢帧（30 分钟丢 11884 帧）。提为 `THREAD_PRIORITY_ABOVE_NORMAL`，队列加深到 8。
6. **GOP 随帧率漂移** —— 关键帧按帧计数，掉帧时 2s 变 4.2s。加 `MF_MT_MAX_KEYFRAME_SPACING` 时间上限。

### 已知限制

见 [README.md 的「已知限制」](README.md#已知限制)。
