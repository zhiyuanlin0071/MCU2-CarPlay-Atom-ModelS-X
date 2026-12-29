# MCU2-CarPlay

在 Tesla Model 3 的 Intel MCU2 车机上直接运行的 CarPlay 接收端。iPhone 插上车内 USB 口即可使用，不需要外接盒子，也不经过浏览器；另有可选的无线连接。

> **阿童木 Model S / Model X 竖屏适配版**：本仓库主分支针对 **Tesla Model S / Model X（Intel Atom MCU2，竖屏 1200×1920）** 做了适配，保持原厂卡片布局，触摸映射已按 QtCar `rotate:90,invertX` 校准（默认 `swap_x`）。改动清单、触控公式、构建与实车验证见 [MODELSX-ATOM.md](MODELSX-ATOM.md)。

[English summary](#english-summary)

| 等待页 | 投屏设置 |
|---|---|
| ![等待页](assets/screenshots/waiting.png) | ![投屏设置](assets/screenshots/settings.png) |

> [!WARNING]
> 这是个人实验项目，与 Apple、Tesla 无关，未经任何认证。它以 root 身份运行在车机上，可能影响中控、蓝牙和音频，也可能影响保修。请只在停车时安装和调试，风险自负。

## 项目状态

各版本的变化见[更新日志](CHANGELOG.md)。

当前正式版本是 **1.0.0**：有线和无线连接、音乐、通话、全屏和倒车后自动恢复都在我自己的车上用过。没有测到的情况和已知问题写在更新日志里。

这个项目是我为自己的车做的，分享出来供有需要的人参考：

- **新功能**：除非我自己用得上，否则不会再开发，功能需求一般不会处理。
- **Bug**：明显的问题欢迎提 [issue](https://github.com/DooperJ/MCU2-CarPlay/issues)，我会尽量修复。请附上车型、固件版本、有线还是无线、复现步骤和[调试日志](#常见问题)。我只有一台车，其他车型和固件上的问题可能无法复现。
- **自己修改**：欢迎 fork，按 GPL-3.0 自由修改和发布。

## 开始之前

缺少任何一项都无法使用：

1. **Intel MCU2 车机**，并且**已经有 root 权限和 SSH 登录**。本项目不提供获取 root 的方法。
2. **MFi 证书和私钥**，需要自备，见[下文](#mfi-证书)。
3. 一台能用 SSH 连上车机的电脑，**Windows、macOS、Linux 都可以**。不需要自己编译。

目前只在以下环境验证过，其他车型、固件和地区未知：

| 项目 | 版本 |
|---|---|
| 车机 | Tesla Model 3，MCU2（Intel Atom A3950） |
| 固件 | 中国区 `2026.26.200.11` |
| 车机运行库 | glibc 2.41、FFmpeg 6（libavcodec 60） |

菜单图标目前只在中国区显示。其他地区需要修改 `webapp/tesla.carplay/webapp.json` 里的 `regions`，未经测试。车机升级固件后，本程序可能失效。

## 功能

- 有线 CarPlay（默认），以及可选的无线 CarPlay（实验性）
- H.264 / H.265 硬件解码，最高 60 帧，支持卡片和全屏显示
- 触控、音乐、通话和 Siri 麦克风
- 倒车后自动恢复 CarPlay
- 通话回声消除
- 向 iPhone 提供车的定位和车速，用不用由 iPhone 决定
- 左侧原厂媒体卡片显示歌名和封面，方向盘可切歌
- 车机应用菜单中的独立图标，以及中文设置界面

## 安装

下面的命令在 Windows（PowerShell）、macOS 和 Linux 上都一样。把 `<车机地址>` 换成你的，`1.0.0` 换成实际下载的版本。

### 1. 准备三个文件

放在电脑的同一个文件夹里：

- `MCU2-CarPlay-1.0.0.tar.gz`：从 [Releases](https://github.com/DooperJ/MCU2-CarPlay/releases) 页面下载，不用解压
- `certificate.p7b` 和 `identity.pk8`：MFi 证书和私钥，取得方法和 MD5 校验见 [MFi 证书](#mfi-证书)

### 2. 传到车机

在这个文件夹里打开终端：

```sh
ssh root@<车机地址> "mkdir -p /tmp/carplay && chmod 700 /tmp/carplay"
scp MCU2-CarPlay-1.0.0.tar.gz certificate.p7b identity.pk8 root@<车机地址>:/tmp/carplay/
```

如果 `scp` 报 `subsystem request failed`，改用 `scp -O` 再试。

### 3. 安装并启动

用 `ssh root@<车机地址>` 登录车机，然后运行：

```sh
cd /tmp/carplay
tar -xzf MCU2-CarPlay-1.0.0.tar.gz
sh MCU2-CarPlay/install.sh
sh /home/thirdparty/carplay/scripts/start-carplay.sh
```

`install.sh` 校验文件后安装到 `/home/thirdparty/carplay/`，不会启动程序。`start-carplay.sh` 首次运行时会自动把 CarPlay 图标注册到应用菜单，**中控屏会黑屏约 10 秒**，请停车操作。

安装成功后，删除车机上的临时文件（其中有私钥）：

```sh
rm -rf /tmp/carplay
```

### 4. 连接 iPhone

1. 在车机应用菜单打开 CarPlay。
2. 用数据线把 iPhone 接到车内前排 USB 口。
3. 在 iPhone 上点“信任”，之后不用再点。

**车机重启后需要再运行一次 `start-carplay.sh`**，图标会重新注册。配对记录和设置都会保留。

### 升级

下载新版安装包，重复第 2、3 步。证书不用再传，会保留原来的；`start-carplay.sh` 会先停止旧版本。

## MFi 证书

iPhone 只连接能出示有效 MFi 配件证书、并能用对应私钥签名的设备。需要两个文件：

| 文件 | 内容 | 大小 | MD5 |
|---|---|---|---|
| `certificate.p7b` | 配件证书（PKCS#7，DER） | 607 字节 | `1c086dbd6461cf7852e1491d85df1bfe` |
| `identity.pk8` | 对应的 EC P-256 私钥（PKCS#8） | 67 字节 | `8686bc96c046f7c1cea589d99cb1f225` |

**本仓库和安装包都不附带证书，也不分发证书。** 可以从 [DiPlay](https://github.com/shihabal3amri/DiPlay/releases) 的安卓安装包里取：

1. 下载最新的 `DiPlay-<版本>.apk`，把扩展名改成 `.zip` 后解压。
2. 取出 `assets/offline-mfi/` 里的两个文件，**保持原样，不要转换格式**。
3. 核对 MD5，两个都要和上表一致：

```sh
# Windows（PowerShell）
Get-FileHash -Algorithm MD5 certificate.p7b, identity.pk8
# macOS
md5 certificate.p7b identity.pk8
# Linux
md5sum certificate.p7b identity.pk8
```

（Windows 显示大写字母，不影响比较。）

MD5 不一致时请重新取一次。证书格式不对时，程序可能照常启动，手机也能配对，但进不了 CarPlay。上表的值取自 DiPlay 0.2.23；如果 DiPlay 以后换了证书，或者你用的是自己的证书，MD5 会不同。

这是很多人共用的实验证书，并非签发给本项目，Apple 随时可能让它失效。只供个人使用，不要再分发。

缺少证书时，安装脚本和主程序都会直接报错退出。请不要公开你的私钥。

## 无线 CarPlay（实验性）

默认是“仅有线”，不会使用车机的蓝牙和 Wi-Fi。要用无线：

1. 停车，打开“投屏设置 → 连接方式”，选“优先有线”并保存。
2. 按界面提示点“添加”，再点“开始”。
3. 在 iPhone 的蓝牙设置里点车名，核对配对码。

以后没插线时会自动无线连接，插线时优先用有线。车机刚唤醒时会先显示几秒“等待蓝牙服务”，准备好后自动连接；不想等的话，点“等待 iPhone”页面上的“立即连接”。

使用条件：

- **车机的 Wi-Fi 开关要打开**，但不用连接任何网络。关着时，提示页面上有“打开 Wi-Fi”按钮。
- **可以同时连着车机 Wi-Fi。** 车机的 Wi-Fi 芯片只有一个信道，CarPlay 的热点会自动跟随：连 5G Wi-Fi 时流畅；连 2.4G Wi-Fi 时也能用，但滑动可能掉帧，程序会提醒你。使用中在 5G 和 2.4G 之间切换，CarPlay 会中断约 10 到 20 秒再自动恢复。
- **手机不能同时和车机自带的蓝牙配对。** 两边用的是同一个蓝牙地址，会互相覆盖密钥。程序发现后会停在提示页：先在车机蓝牙里忘记这台手机，再在手机上忽略这辆车，然后重新添加。

**首次使用蓝牙前，程序会自动给车机的蓝牙沙箱打补丁**，你不需要手动运行脚本，但要知道：

- 车机蓝牙会断开一次，正在进行的通话或蓝牙音乐可能中断；
- 补丁生效期间，原厂蓝牙服务的沙箱防护会放宽；
- 切回“仅有线”不会自动撤销补丁；
- 没有自动回滚。如果蓝牙一直不可用，请按下文撤销，或重启车机。

补丁的具体内容和原理见 [deploy/bsa-kafel-overlay/README.md](deploy/bsa-kafel-overlay/README.md)。

手机第一次接通后会开一个热点（没连 Wi-Fi 时用 5GHz 的 149 信道），并在该热点网卡上添加几条防火墙放行规则。热点会保留下来重复使用，切回“仅有线”、停止程序、删除手机或手机忘记了这辆车时关闭。每次新建都用新的名称和密码。

已在车上验证无线的画面、触控、音乐，以及与车机 Wi-Fi 共存和重新配对；通话、Siri、车机休眠唤醒、有线与无线来回切换、手机离开车辆后的断开处理，还没有充分验证。

## 停止与恢复原厂

以下命令都在车机上以 root 运行：

```sh
cd /home/thirdparty/carplay/scripts

sh stop-carplay.sh                  # 停止程序，保留图标
sh stop-carplay.sh --umount-icon    # 停止程序并移除图标，中控屏会黑屏约 10 秒
sh bsa-dg-overlay.sh revert         # 撤销蓝牙补丁（用过无线才需要）
```

完全卸载：执行后两条命令，再删除 `/home/thirdparty/carplay/`（其中有证书、配对记录和设置）。

程序不写入车机系统分区。图标和蓝牙补丁都是临时覆盖，重启车机后自动消失。

## 常见问题

**应用菜单里没有 CarPlay**
运行 `sh start-carplay.sh --refresh-icon` 重新注册。非中国区请先看上文的 `regions` 说明。

**报错 `No usable MFi credentials`**
证书缺失，或两个文件的格式不对，见 [MFi 证书](#mfi-证书)。

**手机已经配对，但一直进不了 CarPlay**
先核对证书：在车机上运行 `md5sum /home/thirdparty/carplay/mfi/*`，结果要和 [MFi 证书](#mfi-证书)里的一致。不一致就重新取这两个文件，再重复安装的第 2、3 步。

**插线后没有反应**
确认数据线支持数据传输，解锁 iPhone 并留意“信任”弹窗，再重新插拔一次。

**提示“请先移除车机蓝牙配对”**
插线的手机如果也和车机自带蓝牙配对着，电话可能走车机蓝牙，CarPlay 里就没有声音，所以程序会先拦住。按提示在车机和手机两边都忘记对方，画面会自动进入 CarPlay。

**提示“需要重新配对”**
手机上已经没有这辆车的蓝牙配对。先在 iPhone 的蓝牙设置里忽略这辆车（如果还在列表里），再点“重新配对”。

**提示“手机没有允许 CarPlay”**
在 iPhone 的“设置 → 通用 → CarPlay 车载”里允许这辆车。列表里没有的话，重新配对一次，手机询问是否使用 CarPlay 时点允许。

**车机一直搜不到 Wi-Fi**
0.9.1 和更早版本的无线功能会造成这个问题。升级到新版后，重启一次车机。

**图标打开后画面异常、没有声音或无线连不上**
最简单的办法：在“投屏设置”最下面打开“问题反馈”，选择类型后点“确认上传”，记下显示的编号。它会上传最近 30 分钟的日志（包含手机名称），所以要在**重启车机前**、问题刚出现时操作。

也可以自己打包，默认取最近 6 小时：

```sh
sh /home/thirdparty/carplay/scripts/collect-logs.sh
```

它只读取，不改动车机，最后一行会显示压缩包的位置。包里有 CarPlay 的日志，以及原厂 Wi-Fi、蓝牙、网络和音频服务的相关记录；密钥、密码、热点名称和大部分地址会尽量隐去，但**会保留手机名称**，公开前请先看一遍。

需要更详细的过程时，用调试模式启动：

```sh
sh start-carplay.sh --debug
tail -f /run/thirdparty/carplay/carplayd.log
```

CarPlay 自己的日志不记录手机名称、序列号、热点名称和歌曲信息，蓝牙地址只留最后四位；通话时会记录麦克风音量，不保存录音。提交 issue 时请附上车型、固件版本、有线还是无线，以及这段日志。

**新版本有问题，想退回上一版**
安装脚本会把上一版保留在 `/home/thirdparty/carplay/previous/`，把其中的 `bin/` 和 `scripts/` 复制回上一级目录，再重新启动。

## 安全说明

- 程序以 root 运行，会访问 USB、触控、音频、蓝牙和 Wi-Fi。
- AirPlay 配对码是固定的 `3939`；Lockdown 的 TLS 连接不校验对端证书。
- 证书、配对密钥和蓝牙密钥以明文保存在 `/home/thirdparty/carplay/`，私钥和配对文件仅 root 可读。
- **不要**改动程序去探测车内的 Delphi USB 设备（`2996:*`）：越界的描述符请求会让车内 USB Hub 复位。也不要反复复位 USB 口，车机会弹出 USB 设备故障提示。

## 从源码编译

普通用户不需要这一步。程序动态链接车机自带的库，所以要在库版本匹配的 **Ubuntu 24.04 x86_64** 上编译（Windows 可以用 WSL）：FFmpeg 必须是 6.x，glibc 不能比车机的 2.41 新。用其他发行版编译出来的程序，在车上可能无法启动。

```bash
sudo apt install build-essential cmake pkg-config rsync openssh-client \
  libssl-dev libasound2-dev libopus-dev libavcodec-dev libavutil-dev libswresample-dev \
  libva-dev libx11-dev libxext-dev libegl-dev libgles-dev libfreetype-dev fonts-noto-cjk \
  meson ninja-build

third_party/build-webrtc-apm.sh              # 回声消除库，只需编译一次，约 5～10 分钟
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure   # 不需要证书和车机
```

然后任选一种方式安装：

- `./deploy/package.sh` 生成与 Releases 相同结构的安装包，放在 `dist/`，再按上文安装。
- `./deploy/install-to-car.sh root@<车机地址>` 直接传到车上，只传有变化的文件，支持断点续传，适合反复调试。需要 SSH 密钥登录，并把证书放在 `identity/offline-mfi/`（已被 `.gitignore` 忽略）。网络很慢时可以限速，例如 `BWLIMIT=40`（KB/s）。

发布新版本：修改 `CMakeLists.txt` 里的版本号，在 [CHANGELOG.md](CHANGELOG.md) 里加上同名的一节，提交后推送标签（例如 `v1.0.0`），GitHub Actions 会自动编译、测试并发布安装包，更新日志会放进发布说明。

## 目录

```text
src/          主程序：usb、net、apple（iAP2/Lockdown）、airplay、wireless、video、audio、input、ui、tesla
tests/        离线测试
deploy/       打包、安装、启动、停止、图标注册和蓝牙补丁脚本
webapp/       车机应用菜单的图标与配置
assets/       界面图片
third_party/  lwIP 2.2.0（只含编译所需文件）、回声消除库的编译脚本
```

## 许可证

[GPL-3.0](LICENSE)。来源与致谢见 [NOTICE.md](NOTICE.md)。

## English summary

A native CarPlay receiver that runs directly on the Tesla Model 3 Intel MCU2 head unit: wired by default, optional experimental wireless. No external box and no browser streaming.

- **Requirements:** root and SSH access to the car (not covered here), an MFi accessory certificate and private key (not included; take `certificate.p7b` and `identity.pk8` unchanged from `assets/offline-mfi/` in the latest [DiPlay](https://github.com/shihabal3amri/DiPlay/releases) APK and compare their MD5 with the [table above](#mfi-证书)), and any computer with `ssh` and `scp` (Windows, macOS or Linux). Tested only on Chinese firmware `2026.26.200.11`; the menu icon is limited to the `CN` region in `webapp.json`.
- **Install:** copy the package from Releases together with `certificate.p7b` and `identity.pk8` into `/tmp/carplay/` on the car, unpack it there, then run `sh MCU2-CarPlay/install.sh` and `sh /home/thirdparty/carplay/scripts/start-carplay.sh`. Run the latter again after every reboot of the head unit.
- **Building from source** is optional and needs Ubuntu 24.04, because the program links against the libraries on the car.
- **Wireless** relaxes the seccomp sandbox of the car's Bluetooth service at runtime. The patch is applied automatically when wireless is enabled, has no automatic rollback, and is undone by `bsa-dg-overlay.sh revert` or a reboot.
- **Status:** 1.0.0, in use in my own car; what has not been tested is listed in the changelog (Chinese). No new features are planned unless I need them myself. Reports of clear bugs are welcome, and so are forks.
- Personal experiment, not affiliated with Apple or Tesla. Use at your own risk, and only while parked.
