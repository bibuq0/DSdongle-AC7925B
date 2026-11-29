# DS5 Dongle for AC7925B（WL83）

把 **BL616 版 DualSense（DS5）USB 加密狗**移植到 **杰理 AC7925B / AC792N SDK（WL83 板 V1）**。

插上 PC 后，手柄（蓝牙）→ 本板 → PC（USB），对 PC 表现为：

- **DS 模式**（默认）：标准 DualSense（USB HID + UAC 音频），音频/麦克风/震动/灯效/电量全支持；
- **GIP 模式**：Xbox 兼容手柄（xboxgip），支持扬声器与 500 Hz 回报率。

> 参考实现：`ds5dongle-bl616-master`（BL616 + TinyUSB）。除平台强相关部分（杰理 USB 栈、硬件 SRC、任务框架）外，行为尽量照搬。

---

## 一、硬件

| 项 | 规格 |
|---|---|
| 芯片 | 杰理 AC7925B（AC792N SDK） |
| 板卡 | WL83 V1 |
| Flash | 8 MB（GD25Q64） |
| DDR | 8 MB（代码与堆） |
| 时钟 | sys 320 MHz / DDR 200 MHz / HSB 160 MHz |
| 状态灯 | `IO_PORTD_14` | 
| 电源键 | `IO_PORTC_09` |
| FM8625H 天线切换 | `IO_PORTA_14` |
| 调试串口 | UART0（PB00/PB01）@115200 |

## 二、功能状态

### DS 模式（主力，已验证，**全速**）

| 功能 | 状态 |
|---|---|
| USB 枚举（HID + UAC1） | ✅ |
| 按键 / 摇杆 / 触摸板 / 陀螺仪 | ✅ |
| 回报率 | ✅ 250 / 500 / 1000 / 实时（实测 250 / 497 / 995 / 750–800） |
| 速度 | 全速（`sof/s=1000`，`DS5_FORCE_FS=1`），与 GIP 同速，为热切换前提 |
| 扬声器 | ✅ 512→480 多相 sinc 重采样 + Opus 160 kbps VBR |
| 麦克风（UAC 上行） | ✅ |
| 震动 / 灯效 / 电量 | ✅ |
| 双核分配 | 核跑 `speaker_proc()`（重采样+编码）、`mic_proc()`（解码） |

### GIP 模式（Xbox 兼容，已定型）

| 功能 | 状态 |
|---|---|
| 枚举 / announce / descriptor | ✅ |
| 按键 / 摇杆（XInput） | ✅ |
| 扬声器 | ✅ 有声 |
| 回报率 | ✅ ~500 Hz |
| 震动 | ⚠️ 可用但偏顿（10–25 ms 延迟） |
| 麦克风上行（ISO IN） | ✅ 已支持（见下方"GIP 麦克风要点"） |
| 无操作自动关机 | ✅ 默认 30 分钟（`DS5_INACTIVE_MINUTES`，0=关闭） |

> GIP 必须**全速**（`usb_ds5_power_init = 0x40`）：高速下 1 ms 帧变微帧，48 kHz 音频节拍被除以 1000。

### 模式切换（对齐 BL616：关手柄 + 整机重启）

`PS + 左 = DS`、`PS + 右 = GIP`。**切换会让手柄关机并重启板子**：

```c
/* BT 回调：只记目标模式 + 投递，零耗时 */
s_pending_mode = mode;
os_taskq_post_type("app_core", Q_CALLBACK, 2, msg);

/* app_core 任务（对齐 BL616 bt_hid_host_reboot_clean） */
ds5_mode_cfg_save_verified(mode);   /* 写 NV + 读回校验 */
delay_ms(300);                       /* 等 Flash 落盘 */
bt_emitter_cmd_prepare(USER_CTRL_POWER_OFF, 0, NULL);  /* 手柄关机、链路立断 */
轮询等 HID 通道关闭（最多 1s）;
delay_ms(500);                       /* 协议栈断开收尾 */
cpu_reset();                         /* 冷启动按新 persona 枚举 */
```

- 按键到重启 **约 0.8 s**，重启后约 **3 s** 手柄自动 page 回连（bond 保留，不需重配）；
- 为什么不热重枚举：杰理 USB 设备栈**不支持运行中切换 class**（`usb_pause()` 只改 class，
  不复位端点/DMA），release 版必失败，且曾触发 `axi read reserved memory` 复位。详见
  `doc/TODO_mode_switch_release.md`；
- 两模式仍需**同速**（都全速），但不再是切换成功的前提（重启后重新枚举）。

## 工程约束（很重要）

> **BT 回调里只做三件事：读数据、置标志、投递任务。**
> 一切耗时/阻塞/跨子系统操作（Flash 写、USB 拆建、Opus 解码、POWER_OFF、延时等待）
> 必须在 `app_core` 任务里做。

违反这条会出现的典型现象：

| 写错位置 | 现象 |
|---|---|
| 回调里写 NV（Flash） | 模式不生效、卡死、LED 常亮 |
| 回调里发 `USER_CTRL_POWER_OFF` | 手柄 5 秒后才断开（它自己的超时） |
| 回调里跑 `opus_decode` | 栈溢出崩溃 |
| 残留定时器里 `usb_pause` | `axi read reserved memory` 复位 |
| 回调里拆/建 USB | `div0_err`、枚举失败 |

> 注意：debug 版因为串口日志阻塞会“偶然正常”，**只以 release 版表现为准**。

## 三、编译

工具链：`C:\JL\pi32`（杰理 RISC-V 工具链，需在 PATH 或由 SDK 自动引用）。

### 推荐：用构建脚本（自动区分 debug / release）

```powershell
.\tools\build.ps1              # debug：保留串口日志
.\tools\build.ps1 -Release     # release：关闭全部调试日志
```

产物分别落在 `dist\debug\jl_isd.ufw` 与 `dist\release\jl_isd.ufw`；
脚本通过临时改 `DS5_RELEASE_BUILD` 切换，构建后自动还原（`-Keep` 可保留）。

| 模式 | 大小（参考） | 说明 |
|---|---|---|
| debug | ~1325 KB | 有日志，用于排查 |
| release | ~1261 KB | 无日志，用于交付 |

### 手动编译

```powershell
cd sdk
..\sdk\tools\utils\make.exe ac792n_ds5dongle -j8
```

产物：`sdk\apps\ds5dongle\board\wl83\jl_isd.ufw`（以及 `jl_isd.fw`）。

## 四、烧录

```powershell
cd sdk\cpu\wl83\tools
.\isd_download.exe -check-dev-online wl83   # 确认设备在线
cmd /c download.bat                         # 烧录
```

进入下载模式：板上电前按住电源键，或使用工具提示的方式。救砖：拔 USB → 按住电源键 → 插 USB → 保持 10 s，此时枚举为 `WL83 UBOOT1.00` U 盘。

串口日志：UART0 @115200（通常 COM3/COM4）。

## 五、目录结构

```
sdk/apps/ds5dongle/
├── app_main.c             任务表 task_info_table、初始化、按键
├── bt.c                   BT HID 主机层（L2CAP、队列、CRC32）
├── usb.c                  USB 设备模式调度；GIP 逻辑（输入上报/震动/音频）
├── ibtstack.c             BT 协议栈回调
├── common/
│   ├── ds5_usb.c          DS 模式 HID 上报（SOF 节拍、bInterval 切换）
│   ├── ds5_bt.c           DS5 BT 报告解析（0x31/0x39、麦克风、震动）
│   ├── ds5_report.c       DS5 报告结构（输入/输出）
│   ├── ds5_state.c        输出状态聚合（震动/灯效/音量/静音）
│   ├── ds5_audio.c        USB 音频（UAC）与播放/录音管道
│   ├── ds5_hci.c          BT HCI 适配
│   ├── gip.c              GIP 协议引擎（descriptor/命令/rumble/音频控制）
│   ├── gip_audio.c        GIP ISO 音频（解析 OUT、麦克风解码）
│   └── queue.c / crc.c    队列、CRC
├── include/               头文件（app_config.h 为总开关）
└── board/                 板级配置（wl83）
```

## 六、关键配置（`include/app_config.h`）

| 宏 | 默认 | 说明 |
|---|---|---|
| `DS5_RELEASE_BUILD` | `0` | `1` 时关闭全部调试日志（发版用） |
| `DS5_POLL_RATE_DEFAULT` | `0` | DS 模式默认回报率：0=250 / 1=500 / 2=1000 / 3=实时 |
| `DS5_GIP_PROBE` | `1` | GIP 调试探针（发版应置 0） |
| `DS5_FORCE_FS` | `1` | DS 也强制全速（热切换前提，不得关） |
| `DS5_INACTIVE_MINUTES` | `30` | 无操作自动关机（分钟，0=关闭） |

## 七、重要工程约束

1. **512→480 重采样必须保留**（`SPK_RESAMPLE=1`），不得用 1:1 直通替代；
2. 重采样与编码必须在**同一任务**内连续执行；
3. ≥1 KB 缓冲不得放任务栈（`audio_src` 栈仅 4 KB）；
4. 所有 BT 输出包由 BT 层统一填 CRC，业务层不重复计算；
5. **USB 发送只能在任务上下文**：中断、btstack 回调、`delay_us` 忙等都会破坏 ISO 音频（详见 `doc/audio_pipeline_conclusions.md` §11）；
6. 新任务必须在 `app_main.c` 的 `task_info_table` 登记，否则 `task_create` 静默失败。

## 八、文档

见 [`doc/README.md`](../../doc/README.md)：移植清单、音频链路结论、GIP 结论、DS 模式与 BL616 差异、SDK 限制等。

## 九、许可

本工程基于杰理 AC792N SDK（Apache-2.0，见根目录 `LICENSE`），应用层代码同样以 Apache-2.0 发布。

## GIP 麦克风要点（2026-11-29 定版）

1. **`usb_g_iso_write()` 的端点参数必须去掉 DIR 位**：传 `EP & 0x0F`（如 `3`），
   不能传 `0x83`——库内用它做数组下标，带 DIR 位会越界除零复位。配置类 API
   （`usb_g_ep_config` / `usb_enable_ep` / `usb_g_set_intr_hander`）则要带
   `USB_DIR_IN`，两者约定不同。
2. **开麦位在 `0x39` 音频头 `pkt[4]`**（0x7F=开 / 0x7E=关），不是单独的 `0x32`。
   GIP 模式没有 UAC 事件，`gip_audio_set_alt(1)` 里必须调
   `ds5_report_set_mic_enabled(1)`，否则扬声器一出声手柄就停发麦克风帧（只推约 2 秒）。
3. 48k→24k 抽取用 5 抽头 FIR `[1,3,4,3,1]/12`（盒式平均抗混叠不足，会有沙沙声）。

## 已知限制

- **模式切换会关手柄**：对齐 BL616（POWER_OFF + 整机重启），手柄需重按 PS 开机，
  之后自动 page 回连（bond 保留）。详见上方“模式切换”与 `doc/TODO_mode_switch_release.md`。
- **Steam 显示 "Xbox One"**：USB PID 为 `045E:0B12`（Xbox One 系），Steam 按 PID 归类。
  改 `0x0B13` 可显示 Series X，但无功能收益，已回退保持 `0B12`。
- **GIP 模式麦克风音量由主机驱动处理**：DS 模式走设备侧 UAC 增益（已实现，
  `SET_MIC_VOL` → Q8 增益，带每秒 `MIC level peak=… gain=…` 诊断日志）。
