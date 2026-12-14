# MediaServer — 摄像头网页直播 + 录像回放

用 `FFmpegHelper` 采集摄像头原始帧，编码成 H.264 后同时输出三条通路：

```
USB 摄像头
   │ dshow 采集 + 解码（FFmpegHelper，输出 YUV420P）
   ▼
VideoEncoder（libx264 → 回退 h264_mf / nvenc / qsv / amf）
   │  Annex-B 访问单元 + 拆好的 NAL
   ├── LiveHub ────► live555 RTSP 服务     rtsp://<ip>:8554/cam       （VLC / ffplay / PotPlayer）
   ├── HlsWriter ──► HLS 切片             http://<ip>:8080/           （手机浏览器直接看直播）
   └── Mp4Recorder ► MP4 分段录像          http://<ip>:8080/ 页面下方回放
```

手机浏览器不能直接播 RTSP，所以网页端用 HLS 看直播、用 MP4 看录像；RTSP 保留给 VLC/PotPlayer/ffplay。

## 依赖

- **live555 2022.10.01** 静态库（只有 Debug 版）：`..\Live555\live555_test\x64\Debug\lib`，所以本工程只做 `Debug|x64`（sln 里 Release 也映射到它）。
- **ffmpeg 9.1 GPL shared**（lavc 63 / lavformat 63 / avutil 61，**带 libx264**），默认路径为仓库根目录上一级的 `ffmpeg-n9.1-latest-win64-gpl-shared-9.1`。
  `FFmpegRoot` 在 `MediaServer.vcxproj` 与 `FFmpegHelper.vcxproj` 里各定义一处（默认 `$(MSBuildThisFileDirectory)..\..\ffmpeg-n9.1-...`，可用同名环境变量或 `-p:FFmpegRoot=...` 覆盖，不要把本机路径写进仓库）；运行时 DLL 由 PostBuild 从 `$(FFmpegRoot)\bin` 拷到输出目录。
- **必须关掉 vcpkg 集成**：本机执行过 `vcpkg integrate install`，它会把 `vcpkg/installed/x64-windows` 里旧版 ffmpeg 4.4 的头/导入库自动塞进搜索路径，
  导致链接出来的 `FFMPEGHELPER.dll` 依赖 `avcodec-58.dll`（旧 ABI）而不是 `avcodec-63.dll`。两个 vcxproj 里都写了 `<VcpkgEnabled>false</VcpkgEnabled>`。
  判断方法：`dumpbin -imports FFMPEGHELPER.dll | grep avcodec` 应显示 `avcodec-63.dll`。

## 运行

生成配置：`Debug|x64`。

```bat
MediaServer.exe                        :: 自动选第一个摄像头，1280x720@30，码率 2500kbps
MediaServer.exe --list                 :: 只列摄像头设备
MediaServer.exe --index 1              :: 选第 2 个摄像头
MediaServer.exe --camera "OBS Virtual Camera"
MediaServer.exe --size 640x480 --fps 25 --bitrate 1200
MediaServer.exe --rtsp 8554 --http 8080 --rec-sec 300
MediaServer.exe --no-rec               :: 不录像（页面仍可手动开）
```

启动后控制台会打印手机要访问的地址（自动跳过 VirtualBox/VMware 等虚拟网卡）：

```
  手机网页直播:  http://<你的局域网IP>:8080/
  RTSP 直播流 :  rtsp://<你的局域网IP>:8554/cam
```

**手机与电脑要在同一个局域网**；第一次运行 Windows 防火墙会弹窗，选“允许访问”（公用+专用网络）。若没弹窗导致手机连不上，用管理员身份执行：

```bat
netsh advfirewall firewall add rule name="MediaServer8080" dir=in action=allow protocol=TCP localport=8080
netsh advfirewall firewall add rule name="MediaServer8554" dir=in action=allow protocol=TCP localport=8554
```

## 网页功能（www/index.html）

- 直播：HLS（`hls.js` 已随包放在 `www/js/hls.min.js`，不依赖外网 CDN；iOS Safari 走原生 HLS）
- 录像列表：`/api/recordings`，点“播放”直接在页面里回放，支持拖动进度（HTTP Range 206）
- 右上“录像”按钮：`POST /api/record?on=1|0`，随时开始/停止录像
- 状态栏：编码器、分辨率、帧率、码率（`/api/status`）

## 目录结构

| 路径 | 说明 |
| --- | --- |
| `www/index.html` | 手机页面（直播 + 录像列表 + 回放） |
| `www/hls/live.m3u8` `seg*.ts` | HLS 直播切片，保留最近 6 个（约 6 秒） |
| `rec/alert_YYYYMMDD_HHMMSS_NNN.mp4` | 报警录像（前 5 秒 + 后 55 秒），自动生成 |
| `rec/alert_*_small.mp4` `_cover.jpg` | 给飞书推送用的转码副本与首帧截图（列表里隐藏 small） |
| `rec/rec_YYYYMMDD_HHMMSS_NNN.mp4` | 手动录像（网页点“录像”才会产生） |
| `rec/.tmp/` | 正在写入的录像，写完才移进 `rec/`，避免列表里出现打不开的文件 |

## 关键实现点

- **FFmpegHelper 扩展**：新增 `FFmpegYUVInterface`（`FFmpegGetYUVFrame`）和 `AddInputOption` / `GetVideoWidth` 等接口，追加在虚表末尾，原有调用方（TestEXE/GDIPlayer）不受影响。设置了 YUV 回调后解码线程直接输出 YUV420P，不再转 RGB32。
- **线程模型**：live555 是单线程的，所有 Medium 只在事件循环线程创建/销毁；采集线程通过 `LiveHub::onAccessUnit()` 把 AU 投进队列，再用 `scheduler->triggerEvent()` 唤醒事件循环分发（`triggerEvent` 跨线程调用用互斥量串行化）。
- **中途加入**：每个客户端一条独立 `H264LiveSource`（`reuseFirstSource=False`），等下一个 IDR 才开始送，并先补发缓存的 SPS/PPS，避免花屏。
- **SDP 参数集**：`H264VideoRTPSink::createNew(..., sps, spsSize, pps, ppsSize)` 把 SPS/PPS 写进 SDP；`OutPacketBuffer::maxSize` 调到 2MB，防止 720p 关键帧被截断。
- **HLS**：`hls` 封装器是 `AVFMT_NOFILE`，**不能**自己 `avio_open` 那个 m3u8（否则 Windows 上它的 `.tmp → 正式文件` rename 会失败，播放列表永远是 0 字节）。
- **MP4**：`h264` 包在这里被转成 4 字节长度前缀（AVCC），参数集写进 avcC 并从包里剔除；`movflags=+faststart` 保证手机不必下完整段就能起播。


## 清晰度（码率）

编码器自动选择顺序：`libx264 → libopenh264 → h264_mf → nvenc → qsv → amf`。
当前配置（ffmpeg 9.1 GPL 构建）走的是 **libx264**，`--bitrate` 真实生效：

| 配置 | 实测码率 | 观感 |
| --- | --- | --- |
| 1280x720@30, `--bitrate 8000` | 8.2 Mbps (High profile) | 清晰，与摄像头原始画面基本一致 |
| 1280x720@30, `--bitrate 4000` | ~4 Mbps | 清晰，静止场景几乎无差 |
| 640x480@25, `--bitrate 1500` | ~1.5 Mbps | 清楚，适合窄带宽 |

历史问题（已解决，留档）：之前用 vcpkg 的 ffmpeg 4.4 LGPL 构建时只有 `h264_mf`，而 4.4 的 mfenc 不把 `bit_rate` 传给 MFT
（设 6M/20M 都只输出 1.1~1.4 Mbps），720p 在 1.2 Mbps 下必然块状。换到 ffmpeg 9.1 + libx264 后 `--bitrate` 正常。
若某天又退回 `h264_mf`（例如换了没 x264 的 SDK），可用 `--size 640x480 --fps 25` 或 `--encode-size 960x544` 缓解。


## 画面变化报警（网格宏块算法，默认开启）

检测引擎是 **`GridMotionDetector`**（对照海康/大华 NVR 的移动侦测做法），旧的全屏像素计数保留在 `MotionDetector` 里，只用于 `/api/status` 的 A/B 对比。

- **分区**：画面切成 **22×18 = 396 个宏块**（与海康 DVR 的宏块划分一致）。
- **块内平均**：每块用 4×4 采样求平均亮度，和"1 秒前同一块"比较 —— 块内平均天然抹掉高频噪点，静止场景实测 **0 块变化**（旧算法还有 1~2 个像素在跳）。
- **占比判定**：统计"变化块 / 有效块"的百分比，超过 `--grid-ratio`（默认 **8%**）才算可疑，不再数全屏像素。
- **时间确认**：占比连续超标 `--grid-hold`（默认 **1.5 秒**）才真正报警，单帧巧合不再触发。
- **整屏剧变豁免**：占比 ≥ `--grid-scene`（默认 **70%**）视为开灯/日夜切换/遮挡，直接丢弃并重新校准基准，不会报警。
- **遮蔽区**：`--grid-mask "x0,y0,x1,y1"`（22×18 网格坐标，可重复传多次），用来屏蔽电视、窗户、风扇等固定干扰源。
- **预热**：启动前 3 秒不判定（AE/AGC 稳定）。
- **事件状态机（取代固定冷却）**：
  - 空闲 → 占比 > 8% 持续 1.5 秒 → **新事件**（报警 + 开一段录像）
  - 事件进行中（`active`）→ 不重复报警（同一个人走动只算一次）
  - 占比回落到 < `--grid-release`（默认 4%）并持续 `--grid-release-sec`（默认 3 秒）→ **事件结束**
  - 之后再有人进来 → 又是新事件 → **再报一次**（之前 60 秒冷却会把第二个人吞掉，已去掉，`--motion-cooldown` 默认 0）
  - 事件进行中又触发新事件时：上一段录像立即收尾发出（带前导 5 秒），同时用缓冲开新的一段 → 两个人进来 = 两段录像、两条飞书

实测（1280×720 室内）：静止 **0%**；视频源中等运动 **4.3%**；明显运动 **27.8%**；默认 8% 阈值处在这两者之间。

旧算法为什么误报：单一全局像素计数、没有区域概念、没有时间确认、没有剧变豁免 —— 开灯、云影、窗户反光都会直接触发。

### 飞书权限（重要）

上传图片/视频需要自建应用开通 **`im:resource`（或 `im:resource:upload`）** 权限（飞书开放平台 → 你的应用 → 权限管理）。
没开通时脚本会自动降级为只发文字报警（视频仍留在 `rec/`，网页列表里可播放）。

### 飞书配置（本地文件，不进仓库）

复制 `feishu_config.example.json` 为 `feishu_config.json`，填上自己的自建应用凭据和接收会话：

```json
{
  "app_id": "cli_xxxxxxxxxxxxxxxx",
  "app_secret": "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx",
  "chat_id": "oc_xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
}
```

- 放置位置：`MediaServer.exe` 同目录（如 `Debug\feishu_config.json`）；`feishu_alert.py` 也读同目录这份文件（或 `--config` 指定）。
- 优先级：`--feishu-to` > 环境变量 `FEISHU_CHAT_ID` > 配置文件 `chat_id`；`app_id`/`app_secret` 同理（环境变量 `FEISHU_APP_ID`/`FEISHU_APP_SECRET` > 配置文件）。
- `feishu_config.json` 已写入 `.gitignore`，请勿提交。

### 相关参数

```bat
--grid-diff 12          块平均亮度差阈值（0~255），越大越不敏感
--grid-ratio 8          变化块占比阈值（%），22x18=396 块
--grid-hold 1.5         连续超标多少秒才报警（时间确认）
--grid-scene 80         整屏剧变豁免阈值（%），且要求变化"方向一致幅度均匀"才判为光照突变
--grid-release 4        事件解除阈值（%）：变化占比回落到这个值以下
--grid-release-sec 3    低于解除阈值持续多久算事件结束（之后可再次报警）
--grid-mask x0,y0,x1,y1 遮蔽区（网格坐标，可重复）
--motion-cooldown 60    两次报警的最小间隔（秒）
--alert-pre 5           报警前保留的秒数（内存缓冲）
--alert-post 55         报警后继续录的秒数
--no-motion             关闭检测
--feishu-to <chat_id>   推送目标（默认读 feishu_config.json 的 chat_id / FEISHU_CHAT_ID）
--no-feishu             不发飞书
```

手动录像默认关闭：网页上点“录像”才写 `rec/rec_*.mp4`；报警录像与它相互独立。

## 常见问题

| 现象 | 处理 |
| --- | --- |
| `no camera found` | 用 `MediaServer.exe --list` 看设备名，再用 `--camera "名字"` 指定 |
| `InitFFmpeg failed: 1` | 摄像头被其它程序（微信/QQ/浏览器）占用；程序会自动用驱动默认分辨率重试一次 |
| 网页一直“连接中…” | 直播还没产生分片，等 3~5 秒；仍不行点“重新连接”；确认防火墙放行 8080 |
| 手机能开页面但没画面 | 微信内置浏览器可能禁自动播放，点一下播放器；或换 Chrome/Safari |
| RTSP 打不开 | 用 `-rtsp_transport tcp` 试：`ffplay -rtsp_transport tcp rtsp://ip:8554/cam` |
| 录像列表空 | 录像默认开启（`rec-sec` 秒一段），第一段写完才会出现在列表 |
