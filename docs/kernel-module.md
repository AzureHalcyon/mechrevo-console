<!-- SPDX-License-Identifier: CC-BY-SA-4.0 -->
# uniwill-ec 内核模块逻辑图（v1.1）

> 许可：本文档采用 CC BY-SA 4.0；模块源码 `kernel/uniwill_ec.c` 采用 GPL-2.0-only。
>
> 面向审阅：模块做了什么、每个边界怎么判、失败怎么处理。

## 0. 对外接口（userspace ABI）

设备节点 `/dev/uniwill-ec`（misc，0600，`MISC_DYNAMIC_MINOR`，`open()` 还要求
`capable(CAP_SYS_ADMIN)`）。四个 ioctl：

```c
struct uec_io  { __u16 reg; __u8 val; __u8 pad; __s32 ret; };
struct uec_osd { __u32 event; __u32 value; };
struct uec_osdv{ __u32 seq;   __u32 code;  };

#define UEC_IOC_READ	_IOWR('u', 0x01, struct uec_io)	/* reg -> val */
#define UEC_IOC_WRITE	_IOWR('u', 0x02, struct uec_io)	/* reg+val，写完回读校验 */
#define UEC_IOC_WED	_IOWR('u', 0x03, struct uec_osd)	/* _WED(event) -> value，只读用途 */
#define UEC_IOC_OSD	_IOR ('u', 0x04, struct uec_osdv)	/* 通知时刻抓到的 OSD 码 + 序号 */
```

`UEC_IOC_WED` 用来读 ACPI 变量 `SAC1`（热键码，`_WED(0xD2)`）；`UEC_IOC_OSD` 返回内核在
`\_SB.AMW0` 通知回调里当场抓下的请求码，`seq` 每次都变，所以连按同一个键也能区分。
两个 ioctl 都是只读语义，不改任何固件状态。

hwmon（`/sys/class/hwmon/hwmonN/`，`name` = `uniwill_ec`）：

| 属性 | 来源 EC 寄存器 | 说明 |
|---|---|---|
| `fan1_input` | `0x0464:0x0465` | 主风扇 RPM（大端 16 位） |
| `fan2_input` | `0x046C:0x046D` | 副风扇 RPM |
| `temp1_input` | `0x043E` | CPU 温度 ℃ |
| `temp2_input` | `0x044F` | GPU 温度 ℃ |

`devm_hwmon_device_register_with_groups()` 是 `EXPORT_SYMBOL_GPL`，所以模块必须是
GPL 兼容许可（`MODULE_LICENSE("GPL")` = GPL-2.0），否则 `modpost` 阶段直接拒绝链接。

## 1. 加载与探测

```
module_init
 │
 ├─ dmi_check_system({ DMI_BOARD_NAME = "GM6BG0Q" })
 │     └─ 不匹配 → return -ENODEV（非本机型，一行代码都不跑）
 │
 ├─ platform_device_register_simple("uniwill_ec")
 └─ platform_driver_register(&uniwill_ec_driver)
        │
        └─ uniwill_ec_probe(pdev)
             ├─ devm_kzalloc(priv) + mutex_init(priv->lock)
             ├─ acpi_get_handle(NULL, "\\_SB.INOU", &priv->handle)
             │     └─ 失败 → -ENODEV
             ├─ 冒烟读 ec_rd(0x0464)          ← EC 不应答就整个放弃
             │     └─ 失败 → -EIO（不注册 hwmon、不创建设备节点）
             ├─ devm_hwmon_device_register_with_groups("uniwill_ec")
             │     └─ fan1_input / fan2_input / temp1_input / temp2_input（只读）
             ├─ misc_register(&uec_miscdev)
             │     └─ /dev/uniwill-ec，权限 0600，MISC_DYNAMIC_MINOR
             └─ uec_registered = true
```

## 2. 两个对外接口

```
                    ┌──────────────────────────────┐
   用户态            │  /dev/uniwill-ec  (0600 root) │
   root 服务  ──────►│  ioctl UEC_IOC_READ / WRITE  │
                    └──────────────┬───────────────┘
                                   │  struct uec_io { u16 reg; u8 val; u8 pad; s32 ret; }
                                   │
                    ┌──────────────▼───────────────┐
   Vitals/面板  ───►│  hwmon sysfs（fan/temp）      │
                    └──────────────┬───────────────┘
                                   │
                    ┌──────────────▼───────────────┐
                    │  ec_rd() / ec_write_verified()│
                    │  （priv->lock 串行化）         │
                    └──────────────┬───────────────┘
                                   │ acpi_evaluate_*("ECRR"/"ECRW")
                    ┌──────────────▼───────────────┐
                    │  固件 AML：\_SB.INOU.ECRR/ECRW │
                    │  Acquire(UWOL) → 0xFED50000+reg│
                    └──────────────┬───────────────┘
                                   │
                              ┌────▼────┐
                              │   EC    │
                              └─────────┘
```

## 3. ioctl 判据（每条都对应一行代码）

```
uec_unlocked_ioctl(fd, cmd, arg)
 │
 ├─ copy_from_user(&io)                      失败 → -EFAULT
 ├─ io.reg > EC_MAX_REG (0x0FFF)               → -EINVAL   ← 防止越出 EC 窗口打到别的 MMIO
 │
 ├─ UEC_IOC_READ
 │     mutex_lock
 │       acpi_evaluate_integer("ECRR", reg, &v)
 │     mutex_unlock
 │     失败 → -EIO ；成功 → io.val = v & 0xFF
 │
 └─ UEC_IOC_WRITE
       mutex_lock                              ← 写和回读在同一把锁内
         ec_wr_locked(reg, val)  → ACPI "ECRW"
         ec_rd_locked(reg, &back) → ACPI "ECRR"
       mutex_unlock
       写入失败     → -EIO
       回读 ≠ 写入值 → -EIO                    ← 不静默吞掉失败的写
       一致         → 0
```

## 4. open / close / 卸载

```
uec_open
 ├─ capable(CAP_SYS_ADMIN) ?   否 → -EPERM
 └─ 允许（可多次 open，共用同一把 priv->lock）

module_exit
 ├─ if (uec_registered) misc_deregister()   ← 显式标志，未注册就不碰
 ├─ platform_driver_unregister()
 └─ platform_device_unregister()

rmmod 期间若有进程还开着 /dev/uniwill-ec：模块引用计数 > 0 → rmmod 直接失败（实测如此）
```

## 5. 不变量（审阅时重点看这些）

| 不变量 | 落实方式 |
|---|---|
| 不会被非 root 使用 | 设备节点 0600 + `capable(CAP_SYS_ADMIN)` |
| 不会写到 EC 窗口外 | `reg > 0x0FFF → -EINVAL`（读、写都判） |
| 不会静默丢写 | 写后立即回读比对，不等就 `-EIO` |
| 写+回读原子 | 同一 `mutex_lock` 区内完成 |
| 并发安全 | 单一 `priv->lock` 串行化所有 ACPI 调用；固件侧另有 `UWOL` |
| 探测失败不留半成品 | EC 不应答时在注册 hwmon/设备节点之前就返回 |
| 卸载安全 | 注册标志 + misc_deregister 内部 list 检查；fd refcount 阻止带用户卸载 |
| 单次访问成本上界 | 一次 ioctl ≈ 85 µs（ACPI 求值 + MMIO），无睡眠、无分配 |

## 6. 构建与加载

```
make dkms-install            # 拷到 /usr/src/uniwill-ec-1.1，dkms add/build/install
sudo modprobe uniwill_ec     # 或重启，让 /etc/modules-load.d/uniwill-ec.conf 生效
dmesg | tail                 # "hwmon + /dev/uniwill-ec ready (ECRR/ECRW)"
```

DKMS 包名 `uniwill-ec`，版本 `1.1`（`kernel/dkms.conf`）。改了源码之后必须
`dkms remove … --all` 再装：`dkms install --force` 只重装不重编，跑的还是旧 `.ko`
（详见 [troubleshooting.md](troubleshooting.md#4-改了内核模块行为没变)）。

模块只在 DMI 板号 `GM6BG0Q` 上 probe；不匹配直接 `-ENODEV`，不注册任何设备。

## 7. 已知限制

* EC 访问没有超时机制：`MMRW` 里的 MMIO 读若因 EC 不响应而卡住，内核只能记录
  `ECRR/ECRW 0xXXXX took N ms`（阈值 `EC_SLOW_US` = 500 ms，`dev_warn_ratelimited`），
  无法中断那次调用。用户态如何应对见 [troubleshooting.md](troubleshooting.md#1-ec-没响应服务卡住d-态)；
* `0x783`/`0x784` 的写被显式拒绝（`-EPERM`）：这两个是 PL 覆盖寄存器，误写会把 PL1 降下来且
  只能靠再写 0 恢复；
* hwmon 的四个属性全是 `DEVICE_ATTR_RO`，没有任何写路径；改传感器值只能改代码。
