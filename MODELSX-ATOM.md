# 阿童木 Model S / Model X 竖屏适配版

本仓库是 [DooperJ/MCU2-CarPlay](https://github.com/DooperJ/MCU2-CarPlay) 的 **Tesla Model S / Model X（Intel Atom“阿童木” MCU2）** 专用适配分支，基于上游 `v1.0.0`（`e9d3953`）维护。

- **车型 / 硬件**：Model S / Model X，Intel Atom MCU2，17 寸竖屏，X11 主屏 `1200×1920`
- **实测固件**：中国区 `2026.38.3.2`（QtCar `--size 1200x1920 --rotate 0 --touch evdev:/dev/input/touch,rotate:90,range:4096,invertX`）
- **显示形态**：保持原厂卡片布局（上方地图 + 下方 `1180×1040+10+700` CarPlay 卡片 + 底栏），不改全屏、不改 WebApp 清单
- **当前状态**：已装车验证显示正常、触控映射校准通过、界面可点击

## 相对上游的改动（4 个核心文件 + 1 个自愈脚本）

| 文件 | 改动 |
|---|---|
| `src/input/touch_input.cpp` | 屏幕坐标改为竖屏 `1200×1920`；按 QtCar `rotate:90,range:4096,invertX` 实现 `swap_x` 映射并设为默认；支持 `CARPLAY_TOUCH_TRANSFORM` 现场切换 8 种变换 |
| `deploy/start-carplay.sh` | 默认导出 `CARPLAY_TOUCH_TRANSFORM=swap_x`，可命令行覆盖；启动成功后自动 arm `carplay-watchdog.sh`（`CARPLAY_NO_WATCHDOG=1` 可关闭） |
| `deploy/carplay-watchdog.sh` | 新增：`carplayd` 被 `kill -9`/OOM/崩溃后约 5 秒内自动重跑 `start-carplay.sh` 拉起（非上游文件） |
| `src/video/egl_renderer.cpp` | 离屏合成窗口原点 `+10000+0 → +1200+0`；去掉上游用横屏 `kBottomBarY=1100` 对 `parse_i2v_geom` 的裁剪（否则竖屏卡片会被截成 `1180×400`，导致中下部触控被丢弃）；对应更新遮挡过滤与注释；视频着色器增加色彩/亮度调参环境变量（见「画面色彩调优」） |
| `src/shell/carplay_shell.cpp` | 哨兵窗口默认 `pos_x 10000 → 1200` |

画布常量、`webapp.json`、`webapp/*/config` 与上游保持一致，未做改动。

## 触控校准（实车验证）

车机物理触控 `/dev/input/event1` 是 Atmel maXTouch，`ABS_MT_POSITION_X/Y` 均为 `0..4095`。QtCar 用 `rotate:90,range:4096,invertX` 把它转成 `1200×1920` 竖屏坐标，等效公式为：

```text
screen_x = round((1 - raw_y / 4095) * 1199)
screen_y = round( raw_x / 4095 * 1919)
```

- 实测：物理 `(71, 742)` → QtCar 虚拟触控 `(984, 34)`，与公式一致
- 映射枚举：`swap_x`（默认）、`swap_xy`、`swap_y`、`swap`、`direct`、`direct_x`、`direct_y`、`direct_xy`
- 现场校准（无需重编译）：

```bash
CARPLAY_TOUCH_TRANSFORM=swap_x sh /home/thirdparty/carplay/scripts/start-carplay.sh
```

- carplayd 日志应出现：
  `passive touch opened /dev/input/event1 ... screen=1200x1920, map=swap_x`
  以及卡片可见区 `Card INTERACTIVE 1180x1040+10+700`

## 构建与安装

在 **Ubuntu 24.04 x86_64** 上编译（与车机 glibc 2.41 / FFmpeg 6 ABI 一致）：

```bash
sudo apt install build-essential cmake pkg-config rsync openssh-client \
  libssl-dev libasound2-dev libopus-dev libavcodec-dev libavutil-dev libswresample-dev \
  libva-dev libx11-dev libxext-dev libegl-dev libgles-dev libfreetype-dev fonts-noto-cjk \
  meson ninja-build

third_party/build-webrtc-apm.sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
./deploy/package.sh
```

安装与启动（MFi 离线证书 `certificate.p7b` / `identity.pk8` 按上游 README 放到 `identity/offline-mfi/` 或安装目录 `mfi/`）：

```bash
sh install.sh
sh /home/thirdparty/carplay/scripts/start-carplay.sh
```

注意事项：

- `start-carplay.sh` 仅在 `/usr/tesla/UI/assets/web-apps` 不存在时刷新挂载；如果手动改过 `webapp.json`，需要先执行 `sh /home/thirdparty/carplay/scripts/mount-webapp.sh mount`。
- 车机重启后根文件系统恢复原厂，需要重新执行 `start-carplay.sh` 注册 WebApp 图标。
- 无线模式（逆向 `libbsa.so` + kafel 沙箱覆盖）在 Model S/X 上尚未启用与验证，请先只用有线模式。

## carplayd 被杀/崩溃后的自动恢复（watchdog）

- `deploy/carplay-watchdog.sh` 安装到 `/home/thirdparty/carplay/scripts/`，由 `start-carplay.sh` 在启动成功后自动 arm；实效状态、日志均在 `/run/thirdparty/carplay/`（`watchdog.pid` / `watchdog.log`）。
- 判定逻辑：每 5 秒读 `carplayd.pid`。**pidfile 在但该 PID 已不是存活的 `carplayd`**（`kill -9`、OOM、崩溃，PID 被复用也会识别）→ 调用 `start-carplay.sh` 重新拷贝二进制并拉起；连续失败按 5→10→20→30 秒退避，不会热循环。
- 不和手动操作打架：`stop-carplay.sh` 会删掉 pidfile，watchdog 视为「主动停止」保持静默；也可以 `touch /run/thirdparty/carplay/watchdog.pause` 临时暂停自动重启，`--daemon` 或重新 `start-carplay.sh` 会清除暂停。
- 冷重启 / Power Off / 升级后会丢：`/run` 是 tmpfs，watchdog 与图标 bind-mount 一起消失；重新执行一次 `sh /home/thirdparty/carplay/scripts/start-carplay.sh` 即可恢复全部（含 watchdog）。`/etc`、`/service` 为只读 squashfs 且无 cron/systemd，无法做跨重启自启。
- 常用命令：

```bash
sh /home/thirdparty/carplay/scripts/carplay-watchdog.sh --status   # 看门狗/carplayd/暂停状态
sh /home/thirdparty/carplay/scripts/carplay-watchdog.sh --daemon   # 只 arm，不动 carplayd
sh /home/thirdparty/carplay/scripts/carplay-watchdog.sh --stop     # 关闭看门狗（carplayd 不受影响）
sh /home/thirdparty/carplay/scripts/start-carplay.sh               # 万能恢复：重启 carplayd + 缺挂载时重挂 + arm
```

- 实车验证（2026-12-29 23:02）：`kill -9 32676` 后约 1.5 s 看门狗拉起新 `carplayd`（PID 21560），`iPhone 1-1 detected`、首帧 H.264 解密并 VA-API 解码成功，CarPlay 会话自动续上；`stop-carplay.sh` 后 8 秒未被误拉起；再次 `start-carplay.sh` 恢复且只有一个 watchdog 实例。

## 画面色彩调优（视频着色器）

画质基线本身是标准的：VA-API 零拷贝 NV12 → BT.709 limited-range 转 RGB（`Y=(y-16)/219`、`U/V=(c-128)/224`），EGL 选 8/8/8 RGB 配置，无额外压缩。若实车观感比原生 CarPlay 偏灰/偏暗，可在视频着色器里做轻度提亮/增艳，无需改代码：

- `carplayd` 读取以下环境变量（也可写入持久配置 `/home/thirdparty/carplay/video.env`，每行 `KEY=VALUE`，`start-carplay.sh` 启动和看门狗重拉都会自动加载）：

| 变量 | 范围 | 默认 | 作用 |
|---|---|---|---|
| `CARPLAY_VIDEO_BRIGHTNESS` | 0.5–2.0 | 1.0 | 输出亮度乘数（在 gamma 之后） |
| `CARPLAY_VIDEO_CONTRAST` | 0.5–2.0 | 1.0 | 以 0.5 灰为中点的对比度 |
| `CARPLAY_VIDEO_SATURATION` | 0.0–2.0 | 1.0 | 按 Rec.709 亮度做饱和度混合 |
| `CARPLAY_VIDEO_GAMMA` | 0.4–3.0 | 1.0 | `pow(rgb, 1/gamma)`，>1 提亮中间调、不抬黑位 |
| `CARPLAY_VIDEO_RANGE` | `limited` / `full` | `limited` | AirPlay 流按全范围解码时改为 `full` |
| `CARPLAY_VIDEO_MATRIX` | `bt709` / `bt601` | `bt709` | 色彩矩阵 |

- 启动日志会打印一行 `Video colour: range=... matrix=... bright=... contrast=... sat=... gamma=...` 方便确认生效值。
- 调参顺序：只动 `GAMMA`（提亮、保黑）→ 不足再加 `BRIGHTNESS` → 嫌淡加 `SATURATION`、加 `CONTRAST`（≤1.1 以免高光溢出）。改完 `/home/thirdparty/carplay/video.env` 后执行 `sh /home/thirdparty/carplay/scripts/start-carplay.sh` 生效（约 1–2 秒，手机自动重连）。
- **最终定稿档（2026-12-30 用户确认维持，不再调亮）**：`BRIGHTNESS=1.02`、`CONTRAST=1.00`、`SATURATION=1.05`、`GAMMA=1.04`，已写入 `/home/thirdparty/carplay/video.env`；中性档（四项全 1.0）已验证画面无问题，此档只在其上做极轻微提亮，几乎不放大 H.264 压缩颗粒。想完全回退把四项都设为 1 或删除 `video.env` 后重跑 `start-carplay.sh`。
- 界面颗粒感的两个其他来源：`src/ui/canvas.cpp` 的 `backdrop` 抖动（已从 1 LSB 降到 0.25 LSB，并把覆盖函数改为 smoothstep 抗锯齿）、WebApp 图标源图（已做 4× Lanczos 重采样，边缘更平滑）。

## 已验证的交付包

- 包名：`MCU2-CarPlay-1.0.0.tar.gz`
- SHA256：`56ccb189ce1f68868de43f85c32ae0bef24f0c74cdf4b9b7e5a470fe340dd045`（含看门狗脚本、色彩调参、UI 抗锯齿与图标平滑，CI run 52558637676，2026-12-30 00:05）
- 上一版（仅看门狗、未含色彩调参）：SHA256 `659741210f8c6e2c7d123574743e25fa4c7dfac45d607e1aaa1348b104e5a488`
- 验证环境：Ubuntu 24.04 CI 编译 + `ctest` 全部通过，实车 Model S/X Atom MCU2 固件 `2026.38.3.2`

## 与上游同步

```bash
git remote add upstream https://github.com/DooperJ/MCU2-CarPlay.git
git fetch upstream
git rebase upstream/main
```

本仓库默认分支 `main` 即本适配版；适配提交保持独立，方便跟随上游更新或向上游提交 PR。
