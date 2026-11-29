<!-- SPDX-License-Identifier: CC-BY-SA-4.0 -->
# 排错

> 许可：本文档采用 CC BY-SA 4.0；代码采用 GPL-2.0-only。
>
> 本文只处理「已经出问题了怎么办」：症状 → 怎么确认 → 原因 → 处置。
> 探测方法与验证手段见 [field-notes.md](field-notes.md)。

## 1. EC 没响应，服务卡住（D 态）

**症状**：面板数值停止更新、标灰；`mechrevo-ctl` 调用超时；`systemctl status mechrevo-ectl`
一直停在 `deactivating`，`systemctl stop` 也停不掉。

**确认**：

```
dmesg | grep -E 'ECRR|ECRW'            # 有 "ECRR 0x0464 took 1500 ms" 这类警告
journalctl -u mechrevo-ectl | tail     # 出现 Watchdog timeout
ps -eo pid,stat,comm | grep mechrevo   # STAT 是 D（不可中断睡眠）
```

超过 500 ms 的 EC 访问，内核模块会打 `dev_warn_ratelimited`；服务刷新超过 200 ms 会打
`EC refresh took N ms`。这两条是唯一的早期预警，出现任何一条即应停止增加负载。

**原因**：EC 访问最终落到固件 AML 的 `MMRW`——`Acquire(UWOL, 0xFFFF)` 之后直接读写
`0xFED50000 + reg` 的 MMIO。EC 不应答总线时，这次 MMIO 读不会返回：

* 调用线程停在 D 态，`SIGABRT`/`SIGKILL` 都不生效（信号只在返回用户态时投递）；
* 它持有内核模块的 `priv->lock` 和固件侧的 `UWOL`，**新起的服务实例、其它任何读取者都会排在它后面**
  ——受影响的并非单个进程，而是整条 EC 通道；
* 服务里发 `WATCHDOG=1` 的定时器在同一个 `sd-event` 循环里，循环不动 → watchdog 超时 →
  systemd 判定失败并尝试重启，但停不掉，最后 unit 停在 `killing`/`failed`。

也就是说这种故障**能发现，不能自愈**。

**处置**：长按电源键 10–15 s 断电，再开机。EC 断电后复位，通道恢复。
连续两次重启后仍然读不到 EC（probe 就失败、风扇温度全无），才是硬件层面的问题。

**预防**：不应使用随意选择的工具向未验证地址写入；EC 已出现变慢迹象时，不应提高采样频率。
服务侧的 2 s 采样、polkit 结果缓存都是为了压住写入频率。

## 2. 面板窗口或托盘图标不出现

**确认**：

```
pgrep -a mechrevo-panel
xdotool search --name '机械革命控制台'
busctl --user get-property org.kde.StatusNotifierWatcher /StatusNotifierWatcher \
    org.kde.StatusNotifierWatcher IsStatusNotifierHostRegistered
busctl --user get-property io.github.azurehalcyon.Mechrevo.Panel /StatusNotifierItem \
    org.kde.StatusNotifierItem IconName
```

**原因与处置**：

| 现象 | 原因 | 处置 |
|---|---|---|
| 进程在、`xdotool` 能找到窗口，屏幕上却没有 | GNOME Shell 的 stage 状态坏了：`journalctl --user` 里刷 `Can't update stage views actor … is on because it needs an allocation` | 重启 shell **进程**：`kill -TERM $(pgrep -x gnome-shell)`（unit 是 `RefuseManualStop=yes`，别用 `systemctl --user restart`） |
| 顶栏没有图标，但 SNI 属性都正常 | 同上，托盘 actor 也卡在 allocation 上 | 同上；重启后等 2–3 s 面板会自动重新注册 |
| `IsStatusNotifierHostRegistered` 为 `false` | 缺 `ubuntu-appindicators@ubuntu.com` 扩展（GNOME 原生不画 SNI 托盘） | `gnome-extensions enable ubuntu-appindicators@ubuntu.com` |
| 图标显示成问号/占位图 | hicolor 里没有对应名字的 PNG | `make install` 装图标，然后 `gtk-update-icon-cache -f /usr/share/icons/hicolor` |
| 窗口和图标都没有，进程也退了 | 面板崩了 | 看 `journalctl --user -b | grep -i mechrevo` 或前台跑 `mechrevo-panel` 看 stderr |

图标名按档位变化：`mechrevo-mode-office` / `mechrevo-mode-balanced` / `mechrevo-mode-turbo`。

## 3. 托盘菜单弹出来是空白

**原因**：`com.canonical.dbusmenu` 的 `GetLayout` / `GetGroupProperties` / `GetProperty`
必须三处都给全，只给 `visible`/`enabled` 时宿主会渲染出一个只有框的菜单。

**确认**：

```
busctl --user introspect io.github.azurehalcyon.Mechrevo.Panel /MenuBar com.canonical.dbusmenu
gdbus call --session --dest io.github.azurehalcyon.Mechrevo.Panel \
    --object-path /MenuBar --method com.canonical.dbusmenu.GetLayout 0 -1 "[]"
```

第二条命令应该返回带 label 的完整树；返回空树就是这里没给全。

## 4. 改了内核模块，行为没变

**症状**：源码改过，`make dkms-install` 跑完，实际行为还是旧的。

**原因**：`dkms install --force` 只重装，**不重新编译**。

**处置**：

```
sudo dkms remove -m uniwill-ec -v 1.1 --all
sudo make dkms-install
sudo modprobe -r uniwill_ec && sudo modprobe uniwill_ec
```

**确认装的是哪个**：

```
dkms status                                    # 出现 "Diff between built and installed module!" 就是旧的
ls -l /lib/modules/$(uname -r)/updates/dkms/uniwill_ec.ko*
md5sum /lib/modules/$(uname -r)/updates/dkms/uniwill_ec.ko.zst \
       /var/lib/dkms/uniwill-ec/1.1/$(uname -r)/x86_64/module/uniwill_ec.ko.zst
```

两个 md5 不一样，跑的就是旧模块。

## 5. 模块加载不了 / 签名被拒

```
dmesg | tail -20
modinfo uniwill_ec
```

| 日志 | 原因 |
|---|---|
| `Loading of unsigned module is rejected` / `Key was rejected by service` | Secure Boot 开着，签名用的 MOK 没登记进固件；见 [install.md §4](install.md#4-内核模块) |
| `No such device` / `-ENODEV` | DMI 不匹配（不是 GM6BG0Q），或取不到 `\_SB.INOU` 句柄 |
| `Device or resource busy` | 已有功能重叠的模块在跑（例如第三方 `uniwill-laptop`） |

## 6. 服务起不来

```
journalctl -u mechrevo-ectl -b --no-pager | tail -30
```

| 日志 | 原因 |
|---|---|
| `open /dev/uniwill-ec: No such file` | 模块没加载，或缺 `/etc/modules-load.d/uniwill-ec.conf` |
| polkit 相关报错 | 缺 `libpolkit-gobject-1`，或 `polkitd` 没跑 |
| `Failed to attach to system bus` / `Access denied` | 缺 `/etc/dbus-1/system.d/io.github.azurehalcyon.Mechrevo.conf` |
| `status=226/NAMESPACE` | unit 沙箱挡住了；看是不是改过 `ReadWritePaths` |
| `Watchdog timeout` | 见 §1 |

## 7. 写属性被拒绝

```
mechrevo-ctl set Mode turbo
# Failed to set property: Access denied
```

**原因**：polkit 动作 `io.github.azurehalcyon.mechrevo.control` 是 `allow_active=yes`，
只有**活动的本地会话**能写。SSH、后台会话、root 之外的 systemd 服务调过来都会被拒。

**确认**：

```
loginctl show-session "$XDG_SESSION_ID" -p Active -p Remote
sudo mechrevo-ctl set Mode turbo        # root 免 polkit：能过就是授权问题，不是 EC 问题
```

## 8. 蓝牙 / 摄像头不跟随

* `Bluetooth` 走 BlueZ 的 `org.bluez.Adapter1.SetPowered`，需要 `bluetooth.service` 在跑，
  适配器名按 `hci<数字>` 过滤；没有适配器时属性读作 `false`；
* `Camera` 先尝试 V4L2 打开探测，再写 `/sys/class/video4linux/video*/power/control`；
  摄像头被别的程序占用时会被判成「在用」，写入可能不生效；
* 两者都不经过 EC：`journalctl -u mechrevo-ectl | grep -iE 'blue|camera'`。

## 9. 键盘灯与档位设置不一致

```
mechrevo-ctl get KeyboardPower KeyboardLevel KeyboardEffect Mode
sudo cat /var/lib/mechrevo/kblight        # 持久化状态（root 0600）
```

**原因**：服务启动顺序是「读持久化状态 → 应用到 EC」，重启服务后恢复的是用户上次的设置，
并非 EC 当前值。

**如果持久化文件是对的、EC 不对**：EC 丢弃了写。先确认 `0x741` bit0 是否为 1（服务运行期间保持为 1），
再确认写入时没有报错（`journalctl` 里会有一行 `set Keyboard… failed`）。
另外键盘灯的亮灭还会被固件的闲置逻辑修改 `0x78C`，服务下次刷新时会读回来，属正常。

## 10. PL1 / PL2 比档位默认值低

**症状**：换了档位，`mechrevo-ctl get Pl1 Pl2` 还是偏低（例如 48 W 而非 65 W）。

**原因**：EC 的 PL 覆盖寄存器 `0x783`/`0x784` 被写过非 0 值。写入后档位默认值不再生效，
必须写 0 才能恢复。

**处置**：

```
# 内核模块默认拒绝对这两个地址的写；需要按 docs/ec-registers.md §6 改模块或临时放行
# 恢复：写 0x783 = 0、0x784 = 0，然后切一次档位
mechrevo-ctl set Mode balanced
mechrevo-ctl get Pl1 Pl2
```

## 11. 数值显示 `Stale`

`Stale` 是「上一次刷新里有 EC 读失败」的标记，不是缓存过期时间。偶尔为 true 说明 EC 偶尔忙；
持续为 true 按 §1 排查。

## 12. 重启后性能档、电池保养或触摸板键变回默认

**症状**：面板里改过性能档 / 电池保养 / 触摸板键，当场生效；重启服务或重启机器后又回到
默认值（性能档显示 `unknown`、电池保养变回「长效模式」、触摸板键变回启用）。

**确认**：

```
sudo cat /var/lib/mechrevo/mode /var/lib/mechrevo/battery /var/lib/mechrevo/touchpad
journalctl -u mechrevo-ectl -b -n 3 | grep mechrevo-ectl   # 启动时打印的 EC 实际值
```

**原因**：这三项都不在 EC 掉电保留的范围内。服务退出释放 AP 位（`0x741` bit0）时，EC 会把
电池保养档恢复成 BIOS NVRAM 的默认值；断电开机时，固件把性能档写回 BIOS 的 normal 值
（本机 `0x751` 读作 `0x00`），并把触摸板切换键恢复为启用。Windows 版控制台把同类设置写进
BIOS NVRAM 区域做持久化，本项目没有这条通道，改为在 `/var/lib/mechrevo/` 保存用户选择，
启动时重放；EC 已经一致时不写。

**处置**：确认服务版本包含重放逻辑（`/var/lib/mechrevo/` 下会出现 `mode`、`battery`、
`touchpad`）。文件被删或写坏时服务按 EC 当前值启动，在面板里改一次即重新写入；卸载时随
`sudo rm -rf /var/lib/mechrevo` 一并清除。

## 13. 触摸板关掉了，指示灯却不亮

**症状**：在面板中切换触摸板，或按 Fn+F5 之后，GNOME 侧状态变了，但触摸板仍可点击、指示灯不亮；
或者触摸板已停用而指示灯保持熄灭。

**确认**：

```
getfacl -p /dev/hidraw0        # 当前用户应有 rw ACL（由 uaccess 规则授予）
```

切换一次开关，观察触摸板与指示灯是否同时变化。若权限正常而状态仍不一致，先确认面板与
`mechrevo-fnkey` 是否仍为升级前的进程（见 install.md §3）。

**原因**：触摸板开关涉及三层（见 architecture.md §8）。GNOME 的 `send-events` 只决定
libinput 是否投递事件；指示灯只跟随触摸板固件的 HID feature report（本机为 `0x06`：
`0x00` = 关板点灯，`0x03` = 开板灭灯）。旧实现只切 GSettings，固件状态不变，指示灯因此不亮。

**处置**：确认 `data/udev/60-mechrevo-touchpad.rules` 已安装并生效
（`udevadm control --reload && udevadm trigger --subsystem-match=hidraw`），然后重新登录或
重启面板与 `mechrevo-fnkey`。没有该 feature report 的机器自动退回纯 GNOME 路径，触摸板
可以关，但指示灯不会亮。

## 14. 排查纪律

* 不要为了试验反复切 Wi-Fi、拔插电源：一堆 ACPI 事件会把排查信号淹没；
* 不要在 EC 已经开始报警（`took N ms`）时继续加压，也不要用 `strace` 去抓 EC 调用路径——
  那会让本来慢的 EC 更慢；
* 不要直接往未验证的 EC 地址写值：先按 [field-notes.md](field-notes.md) 的方法做只读观测。
