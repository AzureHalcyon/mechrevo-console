<!-- SPDX-License-Identifier: CC-BY-SA-4.0 -->
# mechrevo-console

MECHREVO 蛟龙 16K（Uniwill/TongFang **GM6BG0Q** 准系统）在 Linux 下的控制台实现：
一个 DKMS 内核模块负责 EC 访问与风扇/温度传感器，一个 root 服务对外提供 D-Bus
接口，外加命令行、GTK4 面板、托盘与 Fn 键守护。

> **非官方项目。** 与 MECHREVO（机械革命）、Uniwill、同方无关，也未获其授权或背书。

## 支持机型

| 机型 | 板号 | 状态 |
|---|---|---|
| MECHREVO 蛟龙 16K | GM6BG0Q | 已验证（本文档所有实测数据来自此机） |

内核模块用 DMI 板号做匹配，其它机型上 `modprobe` 直接返回 `-ENODEV`，不执行任何操作。
同方 EC 家族可能共用同一套寄存器，但**未验证**，修改 `kernel/uniwill_ec.c` 中的 DMI 表前应确保存在
退路：向 EC 写入错误可能导致风扇失控或黑屏。

已验证环境：Ubuntu 24.04.5、GNOME 46（X11）、内核 7.0.0-44-generic、RTX 4060 Laptop。
面板与 `mechrevo-fnkey` 走 X11/XI2，**Wayland 会话未验证**。

## 功能

对照 Windows 版控制台（`GamingCenter3 5.17.49.10`）逐项落地：

| 功能 | 出口 | 实现 |
|---|---|---|
| 性能三档（办公 / 均衡 / 狂暴） | `Mode` | EC `0x751` = `0xA0` / `0x20` / `0x30`；选择持久化，启动时重放 |
| 强冷（风扇全速） | `TurboBoost` | EC `0x751` bit6 |
| 电池保养三档（长效 / 平衡 / 工作站） | `BatteryMode` | EC `0x7A6` bit4/5；选择持久化，启动时重放 |
| 触摸板键锁定 | `TouchpadKey` | EC `0x7A6` bit6；选择持久化，启动时重放 |
| 触摸板开关（固件层，含指示灯） | 面板开关 / Fn+F5 | GNOME `send-events` + HID feature report（Surface/Button Switch，本机为 `0x06`；`0x00` 关板点灯，`0x03` 开板灭灯） |
| Fn 锁 | `FnLock` | EC `0x74E` bit4 |
| 关机 USB 充电 | `UsbCharge` | EC `0x767` bit4 |
| Win 键锁定 | `WinKeyLock` | 状态在 `0x768` bit0，`0x767` bit0 翻转 |
| Wi-Fi / 蓝牙 / 摄像头 | `Wifi` `Bluetooth` `Camera` | rfkill + BlueZ / V4L2 |
| OSD（屏幕提示） | `Osd` | EC `0x767` bit2 |
| 键盘背光：开关 / 亮度 0–4 | `KeyboardPower` `KeyboardLevel` | EC `0x78C` bit1 + bit4–7 |
| 灯效：静态 / 呼吸 / 七彩 / 自定义 | `KeyboardEffect` | 静态 1、呼吸 2、七彩 5、自定义 64 |
| 30 色盘 / 自定义 RGB | `KeyboardColor` `KeyboardRgb` | EC `0x769/76A/76B`，写后锁存 `0x767` bit5 |
| 自定义 6 色渐变的每色显示时间 | `KeyboardManual` | 服务端软件渐变，状态存 `/var/lib/mechrevo/kblight` |
| 键盘闲置关灯 | `IdleTimerMinutes` `IdleSeconds` | 读 `/dev/input/event*` |
| 显卡最高性能档 | 面板「性能」页 | NV-CONTROL `NV_CTRL_GPU_POWER_MIZER_MODE`，跟随档位 |
| 屏幕亮度 / 色温 | `mechrevo-session brightness\|gamma` | X11 RandR |
| 监控：CPU/GPU 温度、双风扇、PL1/PL2、PWM、电池 | `Fan1/2` `CpuTemp` `GpuTemp` `Pl1/2` `Pwm1/2` `Battery*` | EC + Node.js 不参与，全在 C 里读 sysfs/EC |

尚未实现（future work）：TGP / Dynamic Boost 上限（`T1WR(0x1171–0x1173)` + `NPCF` 通知）、
风扇曲线写入、UEFI 显卡输出模式切换，以及把 EC 访问放进独立子进程并加熔断
（万一 EC 卡死，只死一个可以放弃的子进程，不拖住整个服务）。

## 架构

```
                  ┌──────────────────────────┐
   GTK4 面板 ─────┤ 只读属性快照（1 s，仅可见）│
   托盘          └────────────┬─────────────┘
                              │ D-Bus (system bus)
   mechrevo-ctl ──────────────┤ io.github.azurehalcyon.Mechrevo
   (CLI, 写属性经 polkit)      │
                  ┌───────────▼──────────────┐
                  │ mechrevo-ectl（root 服务） │  sd-bus + sd-event
                  │ Type=notify, WatchdogSec=30│  常驻约 1 MB
                  └───────┬──────────┬────────┘
                          │          │
        /dev/uniwill-ec ioctl       │ rfkill / BlueZ / V4L2 / /dev/input
                          │          │
                  ┌───────▼──────────▼────────┐
                  │ uniwill_ec.ko (DKMS)      │ hwmon: fan1/2_input, temp1/2_input
                  └───────────┬───────────────┘
                              │ AML \_SB.INOU.ECRR / ECRW
                              │ (Acquire UWOL + MMIO 0xFED50000+reg)
                        ┌─────▼─────┐
                        │    EC     │
                        └───────────┘
```

* `mechrevo-ectl` —— 唯一接触 EC 的进程，监听系统总线；属性写入需要 polkit 授权
  （`io.github.azurehalcyon.mechrevo.control`，`allow_active=yes`，无会话进程直接拒绝）。
* `mechrevo-ctl` —— 命令行客户端，`status / get / set / watch`。
* `mechrevo-panel` —— GTK4 面板与 StatusNotifierItem 托盘；关闭窗口即收进托盘，
  退出只结束界面，不停止 root 服务。
* `mechrevo-session` —— 用户会话工具（触摸板、数字锁定、亮度、色温），无需 root。
* `mechrevo-fnkey` —— 用户会话服务，以 XI2 原始按键事件识别 Fn+F5 这一固件组合键，
  并自行发送 `send-events`，不依赖 `/dev/input` 权限。

细节见 [docs/architecture.md](docs/architecture.md)，EC 寄存器表见
[docs/ec-registers.md](docs/ec-registers.md)，内核模块见
[docs/kernel-module.md](docs/kernel-module.md)。

## 构建

依赖（Debian/Ubuntu 包名）：

```
sudo apt-get install -y build-essential pkg-config \
    libsystemd-dev libudev-dev libpolkit-gobject-1-dev \
    libgtk-4-dev libx11-dev libxrandr-dev libxi-dev libxtst-dev
```

内核模块另需 `dkms` 与 `linux-headers-$(uname -r)`。

```
make            # 输出到 build/
make check      # 干净重建 + -Werror
make help       # 全部目标
```

## 安装

```
sudo make install        # 二进制 + systemd 单元 + D-Bus 策略 + polkit 动作 + 图标 + 自启
sudo make dkms-install   # 编译并登记 uniwill-ec（内核模块），需要 Secure Boot 下已登记 MOK
sudo modprobe uniwill_ec # 或重启，让 /etc/modules-load.d 生效
sudo systemctl enable --now mechrevo-ectl
systemctl --user enable --now mechrevo-fnkey   # Fn+F5 触摸板开关
mechrevo-panel                                  # 或注销重登，托盘图标会自动启动
```

`make install` 支持 `DESTDIR`（打包）和 `PREFIX`（默认 `/usr/local`，给系统包可 `make PREFIX=/usr`）。
完整步骤、Secure Boot/MOK 与卸载见 [docs/install.md](docs/install.md)。

## 使用

```
mechrevo-ctl status                 # 全部属性
mechrevo-ctl get Mode
mechrevo-ctl set Mode turbo         # office | balanced | turbo
mechrevo-ctl set KeyboardEffect breathing
mechrevo-ctl set KeyboardColor 5    # 色盘序号 1..30
mechrevo-ctl watch                  # 属性变化实时打印
```

直接走总线（不依赖 CLI）：

```
busctl get-property io.github.azurehalcyon.Mechrevo \
    /io/github/azurehalcyon/Mechrevo io.github.azurehalcyon.Mechrevo.Ectl Mode
```

## 目录结构

```
src/                     用户态 C（ectl/ctl/panel/page_*/session/fnkey/kblight/gpu/sysmon/tray）
kernel/                  uniwill_ec.c + dkms.conf（DKMS 包名 uniwill-ec 1.1）
data/systemd/system/     mechrevo-ectl.service（root 服务）
data/systemd/user/       mechrevo-fnkey.service（会话服务）
data/dbus/               系统总线策略（允许 own/send/receive 本项目的 bus name）
data/polkit/             写属性的授权动作
data/applications/       桌面入口
data/autostart/          登录自启（--hidden，只留托盘）
data/modules-load/       开机加载 uniwill_ec
data/icons/src/          自绘 SVG 源文件（应用图标与三档托盘图标）
data/icons/hicolor/      由上面渲染出的 PNG（make icons 可重建）
docs/                    架构、EC 寄存器、内核模块、安装、排错、探测方法
LICENSE                  GPL-2.0 全文（代码、数据文件、图标）
LICENSE-DOCS             文档用的 CC BY-SA 4.0 全文
```

## 许可

| 范围 | 许可 |
|---|---|
| `src/`、`kernel/`、`data/`、`Makefile` 等构建与数据文件、图标 | **GPL-2.0-only**（见 [LICENSE](LICENSE)） |
| `docs/` 与 `README.md` 的文字内容 | **CC BY-SA 4.0**（见 [LICENSE-DOCS](LICENSE-DOCS)） |

`data/icons/` 中的图标由本项目绘制（SVG 源文件在 `data/icons/src/`）。

GitHub 的 About 侧栏会把根目录下这两份许可文件都列入许可证列表。

内核模块必须是 GPL 兼容的：它调用 `devm_hwmon_device_register_with_groups`，该符号在内核里是
`EXPORT_SYMBOL_GPL`，非 GPL 模块在 `modpost` 阶段就会被拒绝。

## 文档

| 文件 | 内容 |
|---|---|
| [docs/architecture.md](docs/architecture.md) | 进程与权限边界、D-Bus 接口、事件源、面板结构、键盘灯状态机 |
| [docs/ec-registers.md](docs/ec-registers.md) | EC 寄存器表（地址/位/取值/实测）、热键码、危险寄存器 |
| [docs/kernel-module.md](docs/kernel-module.md) | 内核模块的 probe/ioctl/hwmon 逻辑与失败路径 |
| [docs/install.md](docs/install.md) | 依赖、构建、安装清单、Secure Boot/MOK、卸载、打包 |
| [docs/troubleshooting.md](docs/troubleshooting.md) | 出问题时的症状 → 确认 → 原因 → 处置 |
| [docs/field-notes.md](docs/field-notes.md) | 探测 EC 与逆向接口的方法、工具与实践要点 |

## 来源与风险

寄存器地址、取值与热键码来自本机固件（`\_SB.INOU.ECRR/ECRW`、`_WED(0xD2)` 读到的 `SAC1`）
以及运行时观测；界面行为参照 Windows 控制台的可观察行为重写。

访问 EC 存在理论风险：AML 的 `MMRW` 在 `Acquire(UWOL)` 之后直接读 MMIO，EC 若不应答，
调用线程可以永久停在 D 态。后果与处置见 [docs/troubleshooting.md](docs/troubleshooting.md)；
探测方法见 [docs/field-notes.md](docs/field-notes.md)。
