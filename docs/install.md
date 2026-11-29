<!-- SPDX-License-Identifier: CC-BY-SA-4.0 -->
# 安装

> 许可：本文档采用 CC BY-SA 4.0；代码采用 GPL-2.0-only。

已验证环境：Ubuntu 24.04.5、GNOME 46（X11）、内核 7.0.0-44-generic、RTX 4060 Laptop、
Secure Boot 开启（lockdown = integrity）。

## 1. 依赖

```
sudo apt-get install -y build-essential pkg-config dkms \
    linux-headers-$(uname -r) \
    libsystemd-dev libudev-dev libpolkit-gobject-1-dev \
    libgtk-4-dev libx11-dev libxrandr-dev libxi-dev libxtst-dev
```

运行时还需要：`systemd`、`polkitd`、GTK4 运行库、X11 会话。
NVIDIA 驱动可选 —— 装了才会有「显卡最高性能」项与显卡监控（走 NVML / NV-CONTROL `dlopen`，
缺了只是这几项显示不可用，不影响其它功能）。

## 2. 构建

```
make            # 输出 build/mechrevo-{ectl,ctl,session,panel,fnkey}
make check      # 干净重建，警告即错误
```

## 3. 安装哪些文件

`sudo make install` 会装这些（`PREFIX` 默认 `/usr/local`，可用 `make PREFIX=/usr` 改）：

| 目标路径 | 来源 |
|---|---|
| `/usr/local/sbin/mechrevo-ectl` | `src/ectl.c` 等 |
| `/usr/local/bin/mechrevo-{ctl,session,panel,fnkey}` | `src/*.c` |
| `/etc/systemd/system/mechrevo-ectl.service` | `data/systemd/system/` |
| `/usr/lib/systemd/user/mechrevo-fnkey.service` | `data/systemd/user/` |
| `/etc/dbus-1/system.d/io.github.azurehalcyon.Mechrevo.conf` | `data/dbus/` |
| `/usr/share/polkit-1/actions/io.github.azurehalcyon.Mechrevo.policy` | `data/polkit/` |
| `/usr/share/applications/mechrevo-panel.desktop` | `data/applications/` |
| `/etc/xdg/autostart/mechrevo-panel.desktop` | `data/autostart/` |
| `/etc/modules-load.d/uniwill-ec.conf` | `data/modules-load/` |
| `/etc/udev/rules.d/60-mechrevo-touchpad.rules` | `data/udev/` |
| `/usr/share/icons/hicolor/{24x24,48x48,256x256}/apps/mechrevo*.png` | `data/icons/hicolor/` |

装完 `make install` 会自动 `daemon-reload`、重载 udev 规则并刷新图标缓存与桌面数据库；
它**不会**重启正在运行的服务，升级后需自行执行 `systemctl restart mechrevo-ectl`。
面板与 `mechrevo-fnkey` 也要重新登录或手动重启才会用上新二进制；否则面板仍按旧逻辑切触摸板，
出现「控制台改了但灯和触摸板没变」的现象。

## 4. 内核模块

```
sudo make dkms-install     # 拷到 /usr/src/uniwill-ec-1.1 并 dkms add/build/install
sudo modprobe uniwill_ec   # 或者重启，让 modules-load.d 生效
ls -l /dev/uniwill-ec
cat /sys/class/hwmon/hwmon*/name    # 应出现 uniwill_ec
```

模块只在 DMI 板号 `GM6BG0Q` 上 probe。其它机型 `modprobe` 会返回 `-ENODEV`，
`dmesg` 里能看到 no match 之类的信息——这是设计行为，不是安装失败。

### Secure Boot 与 MOK

Secure Boot 开着时，内核只加载被固件信任的密钥签过的模块。**签名用的密钥由每台机器生成**，
仓库里不带任何私钥或证书：

* Ubuntu 用 `update-secureboot-policy` 在本机生成一对 MOK：`/var/lib/shim-signed/mok/MOK.priv`
  （私钥）与 `MOK.der`（自签证书）；
* DKMS 没配置 `mok_signing_key` 时，Ubuntu 上默认就用这一对（`/usr/sbin/dkms` 里写死的默认路径）；
  如果文件不存在，dkms 会自行调用 `update-secureboot-policy --new-key` 生成、再调 `--enroll-key` 登记。

所以换机器时**不需要、也不应该**把旧机器的 `MOK.priv` 拷过去：那是私钥；而且目标机器的固件
必须登记对应的证书才能加载，拷贝反而多一层风险。由该机器自行生成并登记即可。

登记流程（每台机器做一次，之后一直有效，除非清 NVRAM/换固件）：

```
# 1. 生成（文件已存在可跳过）
sudo update-secureboot-policy --new-key

# 2. 登记：把证书放进固件的 MOK 列表，并设一个一次性密码
sudo update-secureboot-policy --enroll-key
#   等价手动做法：sudo mokutil --import /var/lib/shim-signed/mok/MOK.der

# 3. 重启，在开机时的蓝底 "MOK management" 界面里：
#    Enroll MOK -> Continue -> Yes -> 输入此前设置的一次性密码 -> Reboot
sudo reboot
```

DKMS 也可代为完成：第一次 `make dkms-install` 时若发现密钥缺失，它会生成并触发
`--enroll-key`，随后只需重启并完成第 3 步。

**确认已生效**（本机实测）：

```
sudo mokutil --list-enrolled | grep -A1 "Module Signature key"
#   SHA1 Fingerprint: 9f:b7:c9:d1:…
#   Subject: CN=azurelinux Secure Boot Module Signature key      ← 本机这对 MOK 的名字

modinfo -F signer uniwill_ec
#   azurelinux Secure Boot Module Signature key                  ← 模块确实被它签了
```

注意证书 Subject 是生成时的固定名字（本机为 `azurelinux … key`），**不应**通过
`grep -i dkms` 判定——名字中不含 dkms。应以指纹或 `modinfo -F signer` 核对。

没登记成功时，`dmesg` 会出现 `Loading of unsigned module is rejected` /
`Key was rejected by service`，模块加载不了，服务会以「打不开 `/dev/uniwill-ec`」失败。
若不希望处理 MOK，也可以关闭 Secure Boot，代价是整机减少一层启动链校验。

## 5. 启用服务

```
sudo systemctl enable --now mechrevo-ectl
systemctl --user enable --now mechrevo-fnkey
mechrevo-panel                     # 或者注销重登，自启项会带 --hidden 只留托盘
```

`mechrevo-ectl` 是 `Type=notify` + `WatchdogSec=30`，正常启动会先打一行摘要：

```
mechrevo-ectl: balanced, AC, battery 65/65 W, 1900/1800 RPM, 52/48 C
```

## 6. 验证

```
systemctl status mechrevo-ectl            # active (running)，无 watchdog 重启
mechrevo-ctl status                       # 属性全表
busctl introspect io.github.azurehalcyon.Mechrevo \
    /io/github/azurehalcyon/Mechrevo
busctl --user get-property org.kde.StatusNotifierWatcher /StatusNotifierWatcher \
    org.kde.StatusNotifierWatcher RegisteredStatusNotifierItems   # 应有 Panel
systemd-analyze security mechrevo-ectl    # 暴露度参考值 2.7
```

一次无副作用的写测试（会亮灯）：

```
mechrevo-ctl set KeyboardPower true
mechrevo-ctl get KeyboardPower    # 期望 b true
```

## 7. 卸载

```
systemctl --user disable --now mechrevo-fnkey
sudo systemctl disable --now mechrevo-ectl
sudo make uninstall          # 删二进制、单元、策略、动作、入口、图标
sudo make dkms-uninstall     # dkms remove + 删 /usr/src/uniwill-ec-1.1
sudo rm -rf /var/lib/mechrevo   # 持久化状态：键盘灯、性能档、电池保养档、触摸板键（可选）
```

`make uninstall` 不会去动 `/etc/modules-load.d`——那一行留着也无害，删掉它就不会开机自动加载模块。

## 8. 打包

```
make DESTDIR=$PWD/pkg PREFIX=/usr install
```

`DESTDIR` 模式下不会执行 `daemon-reload` / 图标缓存 / `depmod`，
这些留给包管理器的 post-install 脚本。
