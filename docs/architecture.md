<!-- SPDX-License-Identifier: CC-BY-SA-4.0 -->
# 架构

> 许可：本文档采用 CC BY-SA 4.0；代码采用 GPL-2.0-only。

## 1. 进程与权限边界

| 进程 | 身份 | 入口 | 职责 | 关键资源 |
|---|---|---|---|---|
| `mechrevo-ectl` | root，`Type=notify` | `data/systemd/system/mechrevo-ectl.service` | 唯一接触 EC 的进程；对外提供 D-Bus 属性 | `/dev/uniwill-ec`、`/dev/input/*`、rfkill、BlueZ、V4L2、ACPI netlink、`/var/lib/mechrevo` |
| `mechrevo-ctl` | 用户 | 命令行 | 读属性、写属性（触发 polkit） | 系统总线 |
| `mechrevo-panel` | 用户会话 | 桌面入口 / 托盘 / 自启 | GTK4 界面 + SNI 托盘 | 系统总线（只读快照）、NV-CONTROL（PowerMizer）、sysfs/proc（监控） |
| `mechrevo-session` | 用户会话 | 命令行 | 亮度、色温、触摸板、数字锁定（免 root） | X11 RandR/XTest |
| `mechrevo-fnkey` | 用户会话 | `mechrevo-fnkey.service`（用户单元） | 认固件 Fn+F5 组合键并切触摸板 | X11 XI2 原始事件 |

服务跑在 systemd 的 `@system-service` 沙箱里（`ProtectSystem=strict`、`ProtectHome=yes`、
`RestrictAddressFamilies=AF_UNIX AF_NETLINK`、`CapabilityBoundingSet=CAP_SYS_ADMIN CAP_DAC_OVERRIDE CAP_NET_ADMIN`、
`MemoryDenyWriteExecute=yes`、`UMask=0077`），`systemd-analyze security` 实测暴露度 2.7（OK）。

## 2. 数据通路

**读**：`state_refresh()` 依次读 EC 寄存器与 sysfs/proc，填进 `struct state` 缓存；
属性 get 直接返回缓存，不发 EC 请求；值变了才 `EmitPropertiesChanged`。
所有 EC 读失败都会被计入 `fails`，只要有一个失败就把 `Stale` 置 true —— 面板据此显示陈旧警告，
不会把 0 当作有效读数。

**写**：`prop_set` → polkit 判定 → `set_xxx()`（`ec_update_bits()` 做「读-改-写-回读校验」）
→ 立刻 `EmitPropertiesChanged` 和 `state_refresh()`，再 `arm_refresh(&c, 200000)` 在 200 ms 后
回读一次纠偏。延迟不一致的项（切档后的 PL1/PL2、Win 键锁）单独处理：

* 切档后调用 `arm_pl_settle()`，100 ms 一次、最多 25 次（2.5 s）跟踪 `0x46A/0x46B`，稳定即停；
* `WinKeyLock` 的 EC 状态是异步生效的，setter 先乐观发布，跳过立即回读。

## 3. D-Bus 接口

```
bus name : io.github.azurehalcyon.Mechrevo     (系统总线)
path     : /io/github/azurehalcyon/Mechrevo
iface    : io.github.azurehalcyon.Mechrevo.Ectl
method   : SetSampling(b)                      (无特权; s 中 "Sampling" 只读)
signal   : PropertiesChanged (标准)
```

### 可写属性

| 属性 | 类型 | 取值 | EC 落点 |
|---|---|---|---|
| `Mode` | `s` | `office` / `balanced` / `turbo` | `0x751` = `0xA0` / `0x20` / `0x30` |
| `TurboBoost` | `b` | 强冷 | `0x751` bit6 |
| `BatteryMode` | `s` | `performance` / `balanced` / `healthy` | `0x7A6` bit4–5 = `0x00` / `0x10` / `0x20`（选择持久化，见 §7.2） |
| `TouchpadKey` | `b` | 触摸板键启用 | `0x7A6` bit6（0=启用） |
| `FnLock` | `b` | | `0x74E` bit4 |
| `UsbCharge` | `b` | 关机 USB 充电 | `0x767` bit4 |
| `WinKeyLock` | `b` | | 状态 `0x768` bit0，翻转 `0x767` bit0 |
| `Wifi` / `Bluetooth` | `b` | | rfkill + BlueZ `SetPowered` |
| `Camera` | `b` | | V4L2 `USERPTR`/`STREAMOFF` 探测后写 `video*` 的 `power/control` |
| `Osd` | `b` | | 只写 `/etc/mechrevo/osd` 标志文件，EC 侧无对应位 |
| `KeyboardPower` | `b` | 背光开关 | `0x78C` bit1（0=亮） |
| `KeyboardLevel` | `u` | 0–4 | `0x78C` bits4–7 |
| `KeyboardEffect` | `u` | 1 静态 / 2 呼吸 / 5 七彩 / 64 自定义 | `0x767` bit7、`0x7C5` |
| `KeyboardColor` | `u` | 色盘 1–30（0=自定义 RGB） | `0x769/76A/76B` + 锁存 `0x767` bit5 |
| `KeyboardRgb` | `(uuu)` | 自定义 RGB 0–255 | 同上 |
| `KeyboardBreathing` | `u` | 呼吸色 0–4 | `0x7C5` 低 3 位 |
| `KeyboardManual` | `s` | `r,g,b;…;interval` | 仅存状态，软件渐变 |
| `IdleTimerMinutes` | `u` | 0=不关灯 | 仅存状态 |

### 只读属性

`IdleSeconds`、`Fan1`、`Fan2`、`Pl1`、`Pl2`、`Pwm1`、`Pwm2`、`CpuTemp`、`GpuTemp`、
`BatteryCapacity`、`BatteryCycles`、`BatteryVoltageUv`、`BatteryPowerUw`、`BatteryState`、
`Sampling`、`AcpiEvents`、`AcpiAvailable`、`Stale`、`EcErrors`、`LastOsd`。

电池读数是 `/sys/class/power_supply/BAT*`（内核 ACPI 电池驱动），不是自读 EC。

### 授权

* 写属性需要 polkit 动作 `io.github.azurehalcyon.mechrevo.control`，`allow_active=yes`：
  活动本地会话免提示，后台会话直接拒；
* `euid == 0` 的调用者跳过 polkit（root 本来就能做任何事）；
* polkit 查询复用服务自身的总线连接，单次上限 1 s（`sd_bus_set_method_call_timeout(2 s)` 之下再收紧），
  超时按「拒绝」处理（fail closed），日志一行；
* 判定结果缓存在 16 格表里 60 s，按 sender 名缓存，避免面板滑杆每秒几十次写入把 polkitd 打满。

## 4. 服务内部的事件源（`sd-event`）

| 源 | 触发方式 | 作用 |
|---|---|---|
| ACPI netlink（generic netlink `acpi_mc_group`） | 内核通知 | 热键（模式/亮度/摄像头）、电池与适配器事件；计数进 `AcpiEvents`，连不上时 `AcpiAvailable=false` |
| udev monitor | netlink | 摄像头 `bind`/`unbind` 时刷新 `Camera` 状态 |
| `refresh_src` | one-shot，200 ms – 1.3 s | 写后回读纠偏，具体延时由调用点决定 |
| `sample_src` | 2 s 周期，仅在 `Sampling=true` 时运行 | 面板可见时才刷新传感器读数 |
| `pl_settle_src` | 100 ms，最多 25 次 | 切档后跟踪 PL1/PL2 稳定 |
| `watchdog_src` | 10 s | `WATCHDOG=1`（`WatchdogSec=30`，理论上有 3 次机会） |

`Sampling` 采用**按 sender 计数**：每个 `SetSampling(true)` 的客户端各占一格，客户端掉线
（`NameOwnerChanged`）自动清，不会因为某个客户端崩溃把 2 s 定时器永久留在开启状态。

## 5. 热键与档位

运行期间服务保持 `0x741` bit0（AP-exist gate）为 1。该门控位一旦置起，固件**不再自行切换**
`0x751`——实测连按三次模式键产生三次 ACPI 事件，`0x751` 始终停在 `0x20`。因此模式键由服务处理：

```
ACPI 通知 -> ec_osd(&seq, &code)（只读 ioctl UEC_IOC_OSD）
  code == 176（OSD_FanModeSwitch）-> 读当前 0x751 -> 下一档（office→balanced→turbo→office）-> set_mode()
```

键盘亮度键（59–63）由固件处理，服务只回读 `0x78C` 同步状态。
热键码来自只读 ioctl `UEC_IOC_WED`（`_WED(0xD2)` → ACPI 变量 `SAC1`），见
[ec-registers.md](ec-registers.md#5-热键码sac1)。

## 6. 面板

```
src/panel.c        基础设施：属性快照、控件构造、update_ui、窗口/托盘装配、main
src/ui.h           跨页面共享：struct ui_widgets ui、updating 标志、TOUCH_* 标记、helper 原型
src/page_perf.c    性能页：三档、强冷、显卡最高性能
src/page_general.c 常规页：Win 键、OSD、数字锁定、Fn 锁、触摸板键、USB 充电 + 设备开关行
src/page_light.c   灯光页：开关、四种灯效、30 色盘、自定义调色、每色时间、亮度、闲置计时器
src/page_battery.c 电源页：电池三档 + 读数
src/page_display.c 显示页：亮度、色温
src/page_info.c    设备页：系统信息 + 系统监控
src/tray.c         StatusNotifierItem + com.canonical.dbusmenu
src/sysmon.c       CPU/内存/硬盘/风扇/显卡监控（sysfs + proc + NVML dlopen）
src/gpu.c          NVML（温度/频率/功耗/显存/利用率）与 NV-CONTROL（PowerMizer）
```

要点：

* **一次 `GetAll` 取得全量快照**，不逐属性调用；
* 收到变化的属性用 `touch_prop()` 打标记，`update_ui()` 跳过正在被用户拖动/悬停的控件
  （`prop_touched()`），避免滑杆回弹；
* `Sampling` 只在性能页/设备页可见时打开，切走立刻关：空闲时面板零 D-Bus 轮询；
* 监控数据 1 s 一次，全部走 sysfs/proc/NVML，不起子进程；
* 单实例由 `GtkApplication` 的应用 id 保证；关窗口 = 收进托盘，托盘「退出」只退 UI，
  root 服务继续运行。

## 7. 持久化状态

### 7.1 键盘背光状态机（`kblight.c`）

用户意图（开关/亮度/灯效/颜色/呼吸色/自定义 6 色/每色时间/闲置分钟）持久化在
`/var/lib/mechrevo/kblight`（root 0600），格式是 `key=value` 行：

```
power=1
level=4
effect=1
color=1
rgb=255,0,0
breath=3
idle=30
manual=255,0,0;255,102,0;255,204,0;0,255,0;0,0,255;255,0,255;10
```

写入先写 `kblight.tmp` 再 `rename()`，中途掉电不会留下半个文件。启动时先读文件、再应用到 EC，
应用失败才回退到「读 EC」——这样重启服务不会因为 EC 的实际状态覆盖用户意图。

* 静态/呼吸/七彩由 EC 固件执行（写寄存器即可，零开销）；
* 自定义（effect 64）由服务做软件渐变：每色 5 个过渡步，步长 `0.66 × 每色时间 / 5`，
  颜色之间没有停留，与 Windows 版 `SingleZone.ManualMix` 一致；
* 闲置关灯：每 15 s tick 检查 `/dev/input/event*` 的空闲时间，到点把灯关掉（`dimmed`），
  下一次按键事件恢复；最多同时开 32 个输入设备，按 `dev+ino` 去重，15 s 重扫一次以接住后插入的键盘。

### 7.2 启动时重放的状态（`Mode` / `BatteryMode` / `TouchpadKey`）

一次真实重启的实测结果（重启前设为 `Mode=turbo`、`TouchpadKey=false`、`BatteryMode=healthy`）：

| 属性 | 重启后 | 说明 |
|---|---|---|
| `Mode` | `unknown` | `0x751` 读作 `0x00`，不属于三档；固件开机写回 BIOS 的 normal 值 |
| `BatteryMode` | `healthy` | 服务启动时重放（EC 会复位） |
| `TouchpadKey` | 启用 | EC 复位该位 |

服务把这三项的用户选择分别写入 `/var/lib/mechrevo/`（root 0600，tmp + rename）：

```
mode        office / balanced / turbo
battery     mode=<performance|balanced|healthy>
touchpad    1 / 0
```

启动时在拿到 AP 位、读完 EC 状态之后逐项重放，EC 已经一致时不写。厂商控制台把
`PowerMode` / `BatteryLimitation` / `FnKeyStatus` 等写进 BIOS NVRAM 区域
（`UEFI_Firmware.dll` 的 `ReadUefi`/`WriteUefi`），Linux 没有对应通道，重放本地副本
达到同样效果。`FnLock`、`UsbCharge`、`WinKeyLock` 在同一次重启里保持为测试时设定的值，
由 EC 保存，不需要重放。

## 8. 会话侧工具与 Fn 键

* `mechrevo-session`：`touchpad`（XTest 发合成键）、`numlock`、`brightness <0-100>`（RandR 改背光）、
  `gamma <temp>`（RandR 改伽马表）；
* `mechrevo-fnkey`：以 XI2 的 `XISelectEvents` 在自有窗口上接收原始按键事件，匹配
  「Super+Ctrl+第三个键」这一固件组合。第三个键在 X 里是**未映射键码**：内核 7.0 上是 202
  （evdev 194），6.8 上是 93（evdev 85），所以按集合 `{202, 93}` 匹配。命中后调用 session.c 的
  `send-events` 切触摸板，不经过 `/dev/input` 权限、不经过 uinput。
* **触摸板开关分三层**：GNOME 的 `send-events` 只决定 libinput 是否投递事件；触摸板固件的
  HID feature report（Digitizer Surface/Button Switch，本机为 `0x06`）决定板子是否工作、
  指示灯是否点亮（`0x00` = 关板并点灯，`0x03` = 开板灭灯）；EC `0x7A6` bit6 是厂商的
  「双击角落切换」开关，与指示灯无关。`session_touchpad_set()` 改完 GSettings 后写一次 HID 报告，`mechrevo-fnkey`
  与面板在启动时各同步一次固件状态。写 hidraw 需要权限，`data/udev/60-mechrevo-touchpad.rules`
  用 `uaccess` 把对应的 `/dev/hidrawN` 授给当前会话用户；没有该报告的机器自动退回纯 GNOME 路径。

## 9. 资源与延迟预算

| 项 | 实测/设计 |
|---|---|
| 服务常驻内存 | ≈1 MB（无分配轮询、无子进程） |
| 空闲动作 | 无；只有 10 s 的 watchdog 心跳和必要的 ACPI 事件 |
| 单次 EC 读 | ≈85 µs（ACPI 求值 + MMIO，内核模块测） |
| 面板可见时的采样 | 2 s（服务） / 1 s（监控项） |
| 写属性链路 | 一次 D-Bus 往返 + 一次 EC 写 + 200 ms 后回读 |

## 10. 已知边界

* EC 访问路径（AML `MMRW` → `Acquire(UWOL)` + MMIO）理论上可以让调用线程永久停在 D 态，
  服务会因此失去 watchdog 心跳；这是可发现但不可自愈的故障，处置见
  [troubleshooting.md](troubleshooting.md#1-ec-没响应服务卡住d-态)；
* Wayland 会话下 `mechrevo-panel` 的托盘与 `mechrevo-fnkey` 的 XI2 抓取都未验证；
* 面板与服务的属性刷新是「事件 + 定时回读」的混合模型，极端情况下最多 1.3 s 的显示滞后。
