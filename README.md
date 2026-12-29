# <img src="./web-ui/public/assets/icon-192.png" width="24" height="24"> rtp2httpd - IPTV 流媒体转发服务器

本仓库是 [stackia/rtp2httpd](https://github.com/stackia/rtp2httpd) 的 fork。在保留上游转发、FCC、M3U/EPG 和 Web 播放器功能的基础上，新增了**回看节目 MP4 下载**与**内置 FFmpeg 单文件部署**。

- 上游文档：[rtp2httpd.com](https://rtp2httpd.com)
- English Documentation：[rtp2httpd.com/en](https://rtp2httpd.com/en)
- 本仓库新增功能的说明：[回看下载](#-回看下载-mp4)、[内置 FFmpeg](#-内置-ffmpeg单文件部署)

## ✨ 本仓库新增功能

### 🎬 回看下载 (MP4)

内置播放器的回看节目单中，已经播出并且频道配置了 `catchup-source` 的节目，右侧会显示下载按钮。点击后，服务端会按节目起止时间请求回看流，并将结果保存为标准 MP4：

- 视频流直接复制（H.264），不重新编码；音频转码为 AAC 128 kbps，兼容性更好。
- 输出为**标准 MP4**：文件末尾带完整的 `moov` 索引，下载完成后播放器可以正常显示时长、拖动进度条。
- 通过 HTTP `Transfer-Encoding: chunked` 流式发送，下载结束时发送明确的结束块，兼容 Android WebView（如 Via 浏览器）的下载管理器。
- 下载使用带完整参数的 GET 地址触发（`url`、`duration`、`filename`、`r2h-token`），不再依赖 POST 请求体。
- 支持上游 `catchup-source` 模板（如 `flussonic`、`append` 等）。
- 视频直接复制、音频转码在服务端完成；播放器日常播放仍然没有转码开销。

下载接口：

```text
GET /download.mp4?url=<相对回看地址>&duration=<秒>&filename=<文件名>&r2h-token=<token>
```

服务端会返回 `Content-Type: video/mp4` 和 `Content-Disposition: attachment`。回看流由 rtp2httpd 再次向本机拉取，因此请保证 `maxclients` 至少为 2。

### 📦 内置 FFmpeg（单文件部署）

默认情况下，下载功能调用外置 `ffmpeg`（可通过 `ffmpeg-path` 指定路径）。也可以把 FFmpeg 静态库直接链接进 rtp2httpd：

- 编译时启用 `-DENABLE_FFMPEG=ON -DFFMPEG_ROOT=<FFmpeg 安装前缀>`；
- 静态链接 `libavformat`、`libavcodec`、`libswresample`、`libavutil`；
- 部署时只需要一个 `rtp2httpd` 可执行文件，不再需要安装 ffmpeg 或额外部署 ffmpeg 静态二进制；
- 内置 FFmpeg 的 aarch64 静态单文件约 3.7 MB；
- 未启用 `ENABLE_FFMPEG` 时，仍然保持原来的外置 FFmpeg 模式。

内置 FFmpeg 的裁剪构建方式见 [安装文档](docs/guide/installation.md) 的“内置 FFmpeg（单文件部署）”一节。

## 📡 核心功能特性

### 多协议支持

- **RTP->HTTP**：将组播 RTP/UDP 流转换为标准 HTTP 流
- **RTSP->HTTP**：RTSP 转为 HTTP 视频流，完整支持 RTSP/RTP 协议栈，支持 UDP NAT 穿透 (STUN)
  - 可以实现 IPTV RTSP 时移源的回看
- **HTTP->HTTP**：完整反向代理，可以将 IPTV 内网 HLS 源代理到局域网、公网
- **udpxy 兼容性**：完全兼容 udpxy URL 格式
- **M3U 播放列表集成**：支持 M3U/M3U8 格式，自动识别并转换节目地址，提供标准化的播放列表
  - 支持外部 M3U URL
  - 智能识别 RTP/RTSP URL 并转换为 HTTP 代理格式
  - 自动处理 `catchup-source` 时移回看地址
  - 通过 `http://<server:port>/playlist.m3u` 访问转换后的播放列表
- **抗丢包抗抖动**：支持乱序恢复、FEC 前向纠错技术
  - 自动纠正乱序到达的 RTP 包，消除网络抖动导致的花屏
  - 支持 Reed-Solomon FEC 冗余恢复，可抵抗轻度丢包（需组播上游支持 FEC）
- **频道快照**：支持通过 HTTP 请求快速获取频道快照图片，降低播放端解码压力

### FCC 快速换台技术

- **支持运营商 FCC 协议**：搭配运营商 FCC 服务器，实现毫秒级换台响应，接近原生机顶盒的体验
- **快速解码**：FCC 保证换台时迅速提供 IDR 帧，可供播放器立即解码

### 实时状态监控

- **Web 状态页面**：通过 `http://<server:port>/status` 查看实时运行状态
- **客户端连接统计**：显示每个连接的 IP、状态、带宽使用、传输数据量
- **系统日志查看**：实时查看服务器日志，支持动态调整日志级别
- **远程管理功能**：通过 Web 界面强制断开客户端连接

### 内置播放器

- **浏览器直接使用**：内置 Web 播放器，桌面/移动端 UI 自适应
- **快速起播**：搭配 FCC 可实现快速起播、快速换台
- **EPG 与回看**：支持 EPG 电子节目单、时移和回看（`catchup-source`），并可将回看节目下载为 MP4
- **画质增强**：支持自动反交错、AMD FSR 1 超分辨率技术，优化 576i / 1080i 在现代 2K/4K 屏幕上的表现
- **零开销播放**：前端纯 Web 实现，日常播放不需要服务端解码或转码

### 高性能优化

- **非阻塞 IO 模型**：使用 epoll 事件驱动，高效处理大量并发连接
- **多核优化**：支持多 worker 进程，充分利用多核 CPU
- **缓冲池优化**：预分配缓冲池，多客户端按负载共享，避免慢客户端吃满资源
- **同源复用**：同一工作进程内共享组播订阅、RTP 处理和批量缓冲，减少重复工作
- **轻量化**：使用纯 C 语言编写，适合运行在路由器、光猫、NAS 等嵌入式设备上
  - 核心程序小巧；启用内置 FFmpeg 的 aarch64 静态单文件约 3.7 MB
- 性能测试报告（上游）：[rtp2httpd.com/reference/benchmark](https://rtp2httpd.com/reference/benchmark)

## 🛠 构建

默认构建使用外置 FFmpeg：

```bash
pnpm install --frozen-lockfile
pnpm run web-ui:build

cmake -B build -DCMAKE_BUILD_TYPE=Release -DENABLE_AGGRESSIVE_OPT=ON
cmake --build build -j"$(getconf _NPROCESSORS_ONLN)"
```

内置 FFmpeg 单文件构建：

```bash
# 先按 docs/guide/installation.md 构建 FFmpeg 静态库到 /opt/ffmpeg-aarch64-musl
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_FFMPEG=ON -DFFMPEG_ROOT=/opt/ffmpeg-aarch64-musl
cmake --build build -j"$(getconf _NPROCESSORS_ONLN)"
```

启用内置 FFmpeg 后，`ffmpeg-path` 配置会被忽略。详细的 FFmpeg 裁剪配置、交叉编译步骤和依赖说明见 [安装文档](docs/guide/installation.md)。

## 📹 演示效果

### 快速换台 + 时移回看

https://github.com/user-attachments/assets/ca1a332f-d6e7-4a1e-be88-92bef67758b3

> [!TIP]
> 快速换台需要使用针对 IPTV 优化的播放器，例如 [mytv-android](https://github.com/mytv-android/mytv-android) / [TiviMate](https://tivimate.com) / [Cloud Stream](https://apps.apple.com/us/app/cloud-stream-iptv-player/id1138002135) 等（视频中的播放器是 mytv-android）。
> 常见普通播放器（如 PotPlayer / IINA）没有专门优化起播速度，FCC 效果不明显。

### 内置播放器

https://github.com/user-attachments/assets/d3dab0c0-03c4-453b-86ae-85406e5208eb

> [!TIP]
> 需要配置 M3U 播放列表后使用，通过浏览器访问 `http://<server:port>/player` 打开。受限于浏览器解码能力，一些频道可能不支持（表现为无音频、画面黑屏）。

### 实时状态监控

<img width="2890" height="1762" alt="web-dashboard" src="https://github.com/user-attachments/assets/09ad1e6e-f21f-4635-9706-04833063ba1b" />

### 25 条 1080p 组播流同时播放

https://github.com/user-attachments/assets/9d531ab6-6c35-4c50-802a-71f88b6b22c5

> [!NOTE]
> 单流码率 8 Mbps。总仅占用 25% CPU 单核 (i3-N305)，消耗 4MB 内存。

## 📖 文档

- [回看下载与 Web 播放器](docs/guide/web-player.md)
- [安装与内置 FFmpeg 构建](docs/guide/installation.md)
- [上游文档](https://rtp2httpd.com)
- [English Documentation](https://rtp2httpd.com/en/)

首次搭建 IPTV 组播转发服务、对相关网络知识比较陌生（DHCP 鉴权、路由、组播、防火墙）时，推荐先看 [搭建教程](https://rtp2httpd.com/reference/related-resources#iptv-搭建教程)。

## 📄 开源许可

本项目基于 GNU General Public License v2.0 开源协议发布。这意味着：

- ✅ 可以部署在商业环境中（如企业内部使用）
- ✅ 可以基于它提供收费的 IPTV 转发服务
- ✅ 可以在有偿 IPTV 咨询服务中使用本软件
- ✅ 可以销售包含此软件的硬件设备
- ⚠️ 如果修改代码，必须公开修改后的源代码
- ⚠️ 如果分发二进制文件，必须同时提供源代码
- ⚠️ 不能将其闭源后再销售

如果启用内置 FFmpeg，FFmpeg 库按其自身的 LGPL v2.1 或更高版本许可发布；静态链接和分发时请同时遵守 FFmpeg 的许可要求。

## 🙏 致谢

- 原始项目 [oskar456/rtp2httpd](https://github.com/oskar456/rtp2httpd) 的开发者们
- [FFmpeg](https://ffmpeg.org/) 项目
- 愿意在互联网上公开 FCC 协议细节的业内人士
- 所有测试和反馈用户
