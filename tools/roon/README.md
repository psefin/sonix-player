# HiBy R3 Pro II 的 Roon 播放终端

这个开发版基于 Sonix v1.3.4。Squeezelite 直接从 Roon Server 接收音频。Sonix R3 Pro II 扩展使用 Roon Transport 和 Image API，提供曲目信息、封面、进度和播放控制。两条连接独立，扩展中断时音频仍可播放。无需另装 LMS。

## 1. 准备 Roon

在 Roon 的 Settings → Setup 打开 **Enable Squeezebox Support**。如果同网段有 LMS，请先停止它，避免端点连接到另一个服务器。参见 [Roon 官方说明](https://help.roonlabs.com/portal/en/kb/articles/squeezebox-setup)。本项目使用第三方 Squeezelite 客户端，尚未在实际 Roon Server 和 R3 Pro II 上联调。

## 2. v8 直连 Roon API 与设备绑定

播放器直接通过局域网发现 Roon Server，按 [Roon 扩展接口](https://github.com/RoonLabs/node-roon-api) 注册、订阅区域变化并获取封面。Surface 只需运行 Roon Server，无需 Node.js 或额外常驻程序。请在可信的同一局域网使用，发现使用 IPv4 UDP 9003，控制使用服务器公告端口上的明文 WebSocket。当前针对单台服务器，多个服务器同时应答时尝试最先发现的服务器。

按第 3 节安装并打开接收器后，在 Surface 的 Settings → Extensions 中启用 **Sonix R3 Pro II**。播放器会尝试将授权保存在内部存储，恢复出厂设置会清除它。请勿分享授权文件。旧版用户需先把卡根目录的 sonix-roon.txt 移走，否则会继续使用旧版桥接模式。

### 首次选择与改绑

新设备仅在恰好有一个输出名为 **Sonix R3 Pro II** 时自动绑定。若已改名或有重名，请点“选择播放设备”，在列表里选择 R3 对应的输出。列表显示当前服务器各区域的输出，名称下方有 ID 尾号。无法区分时，可先在 Roon 中为本机起一个易识别的名称。

绑定记录包含服务器 core_id 与输出 output_id，保存在播放器内部，恢复出厂设置会清除。设备改名、重启或切换分组后仍按 ID 匹配。已选输出离线时，不会自动控制同名设备。右上角齿轮可随时改绑、关闭接收或查看缓存和连接状态。选择只改变封面和控制对象，音频目的地仍由 Roon 指定。选错设备会控制其他房间。

### v8 播放界面

- 下拉控制中心的播放卡使用当前专辑封面作为背景，支持 Roon 和本地播放器已加载的封面。点击 Roon 曲名区域可以返回播放页。切换至无封面曲目时恢复默认背景。
- Roon 播放页根据封面调整背景、进度条和播放键颜色。点封面进入大图模式，再点返回。两种模式都可以在封面上左滑切下一首、右滑切上一首。返回上一页的手势请从封面外开始。
- 正常播放时，进度条下方显示实际输出的 PCM 采样率。原始编码和源文件位深不在该读数中。允许跳转时拖动进度条可以预览时间，松手后跳转。
- 直连时点右上角的队列按钮浏览当前输出的播放队列，最多显示 32 项，仅支持查看。离开队列页后停止订阅。
- 在 Roon 播放页息屏时，接收模式下唤醒仍保留该页。其他页面沿用原有屏保设置。

| 播放器控制状态 | 操作 |
|---|---|
| Finding Roon API | 检查是否在同一网段，Wi-Fi 隔离、组播或防火墙是否影响发现 |
| Enable in Roon > Extensions | 在 Roon 扩展设置中授权播放器 |
| Select output | 点“选择播放设备”或右上角齿轮，选择 R3 对应的输出 |
| Output offline | 已绑定的设备离线，等待它恢复或手动改绑 |
| Roon API connected | 选择该区域播放，检查封面、标题、艺人、专辑、进度和按键 |
| Roon API reconnecting | 控制连接断开，播放器将自动重试 |

### 音频状态

| 显示 | 说明 |
|---|---|
| Finding Squeezebox server | 正在发现服务器 |
| Connected · Waiting for play | 控制连接已建立，等待服务器播放指令 |
| Connecting · TCP / Audio connection failed · TCP | 正在建立音频连接或已失败。记录端口和 Surface 使用的网络接口 |
| Waiting for HTTP / Audio HTTP error | 等待音频服务器响应或响应异常。错误值 0 表示未收到完整响应头 |
| Buffering · TCP | 仍在等待输入缓冲 |
| Waiting for samples · p / f | 已收到数据，尚无可输出样本。p 表示 PCM，f 表示 FLAC |
| Buffered … frames | 已解码，等待达到起播帧数 |
| Waiting for server start | 已解码，输出停止或暂停，等待服务器开始播放 |
| Scheduled start | 正在等待定时起播或短暂延迟 |
| Unsupported codec / Decode error / Invalid PCM parameters | 不支持的格式、解码出错或 PCM 参数异常 |
| Preparing | 正在预存解码后的音频 |
| PCM … Hz · … ms · Refill … | 当前采样率、解码队列剩余时长和本次接收累计补缓冲次数 |
| Rebuffering | 解码队列持续耗尽，正在重新积累音频 |
| DAC open failed / DAC write failed | 本机音频输出打开或写入失败 |

### v4 弱网测试

在相同位置用同一首歌对比 v3 和 v4，建议先测试 44.1 或 48 kHz，再测高采样率。毫秒数只包括 Squeezelite 已解码的音频，不含网络输入和 DAC。若断音时毫秒数降至零、Refill 增加，说明上游供数或解码未能跟上；不能仅凭此判断 Wi-Fi 信号强弱。如果断音时缓存依然充足，记录有线耳机、蓝牙或 USB 输出方式以及息屏状态。歌曲结尾的自然耗尽不代表网络故障。

v4 将输入缓存从 512 KiB 调到 1 MiB，解码缓存从 2 MiB 调到 3 MiB，ALSA 请求缓冲从 120 ms 调到 240 ms，实际值由设备决定。自动起播先保留 v3 的握手方式，再尝试预存 1.25 秒音频，额外等待上限约 750 ms。服务器定时起播不主动延迟。播放中解码队列连续空约 180 ms 后进入补缓冲，目标 1.75 秒，恢复供数后最多额外等待约 1.2 秒。长时间断网、持续带宽不足仍可能中断。

如果跳曲太快，打开开发者选项 Log to microSD 后重试一次，查看卡根目录 .local/sonix_player.log 中的 sonix-sq: 和 audio: 行。日志中 stream 后的地址和端口是服务器下发的音频目标。若和 Surface 的局域网地址不符，检查 VPN、虚拟网卡及其他网络接口。可遮盖个人信息后提供相关行。不要发送配对文件。

## 3. 在 R3 Pro II 上试用

需要已有支持 microSD 开发启动的 Sonix 固件。原厂系统不能直接运行此文件。

1. 备份卡根目录已有的同名文件，把开发版 `sonix_player` 放在 FAT32 microSD 根目录。文件名保持原样。
2. 在 About 连点五次 Build number，在 Settings → Developer options 打开 Run dev build from microSD，然后重启。无需刷写 .upt。要恢复已安装版本，可关闭该选项或移走卡上的 sonix_player 再重启。
3. 连接 Wi-Fi，关闭 AirPlay，退出 USB DAC 和蓝牙接收模式。进入 Wireless，在图标区向上滑动或点右上角向下箭头，点第四行的 Roon，打开 Squeezelite。向下滑动或点向上箭头可回到无线页顶部。为方便回退，每次重启默认关闭。
4. 在 Roon → Settings → Audio 启用 Squeezebox 端点，名称可以自定义。分组播放时控制会作用于整个组。
5. 在 Roon → Settings → Extensions 启用 Sonix R3 Pro II。若出现设备选择提示，点选本机的输出。先调低耳机音量，选择这个区域播放。音量侧键调节本机音量，不会改写 Roon 的音量。播放页与控制中心可切歌和暂停，曲目允许跳转时可以拖动进度。按键遵循 Sonix 现有映射。
6. 退出页面仍保持接收，停用时请关闭开关以节省电量。本地播放请求正在使用的 DAC 时会结束接收。已暂停的接收器仍可被 Roon 唤起。

## 故障定位

- 看不到音频设备时，先检查 Wi-Fi 是否允许局域网广播、Squeezebox Support 和其他 LMS 实例。播放器使用 SlimProto 自动发现。若使用第三方 Roon 插件，请确认它向客户端提供 Squeezebox 服务。
- 需要本机控制但未显示 Roon API connected 时，对照第 2 节检查直连状态。未启用扩展时请使用 Roon Remote 控制。
- 音频端点支持 PCM 和原生 FLAC。自动播放的第一阶段启动门槛上限为 200 ms，另有最小帧数要求。请求双声道，采样率列表为 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz。内部使用 32 位容器。高采样率、实际 DAC 输出、同步、息屏和断网重连均需真机验证。首测建议从 44.1 或 48 kHz 开始。
- 反馈问题时可提供设备型号、Sonix 版本、Roon 版本、输出名称、播放格式、操作顺序及开发选项日志。请勿附上配置令牌。

## 从源码构建

在仓库根目录执行。先满足主 README 的 host / target 构建依赖。主机版另需 libFLAC 开发包及 flac 命令行工具，目标版通过 tools/squeezelite/flac.sh 自动构建静态 libFLAC 1.5.0，需要 curl、sha256sum 及 tar。

```sh
make -C sonix-player -j6 roon
tools/squeezelite/build.sh host
make -C sonix-player -j6 host
python3 tools/squeezelite/test_pcm.py
python3 tools/squeezelite/test_pcm.py --mips  # 需要 qemu-mipsel-static
python3 tools/squeezelite/test_jitter.py --mips
(cd tools/roon && npm ci --ignore-scripts)  # 仅用于开发测试
node --test tools/roon/bridge.test.js tools/roon/receiver.test.js
```

`make roon` 将辅助程序嵌入 `sonix-player/sonix_player`。有缓存时后续 make target 也会嵌入它，make clean 会清除缓存。辅助程序由 [Squeezelite](https://github.com/ralph-irving/squeezelite/tree/b02a9ac77794c9914fa2b70caa98010e9f23cc2d) 和 tools/squeezelite/sonix.patch 构建，沿用 GPLv3 或更高版本。可以指定 SQ_SOURCE 为含该提交的本地 git 仓库路径。原版 stdout 不含帧头，不能直接替换。若 WavPack 官方源不可用，可从 [Debian 源码归档](https://deb.debian.org/debian/pool/main/w/wavpack/wavpack_5.6.0.orig.tar.bz2) 获取 5.6.0，放到 sonix-player/wavpack-5.6.0.tar.bz2。
