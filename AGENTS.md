# 项目协作约定

## 参考项目基准

**DS 模式以 `C:\Users\27877\Desktop\bldev\ds5dongle-bl616-master`（BL616）为基准。**

- BL616 是已验证可用的成熟项目，**除非有充分理由，行为、参数、时序、错误处理都应照搬**；
- 只有**平台强相关**的部分才自研：Jieli 硬件 SRC、USB 设备栈接口（`usb_device_mode`/`custom_hid`/UAC1）、`task_info_table` 任务框架；
- 任何"有意偏离 BL616"的决定，必须登记在 `doc/ds_mode_bl616_alignment.md` 并写明原因，否则视为缺陷；
- 改动遵循**一次只改一个变量**：改完烧录验证，再进入下一项（避免出现无法归因的砖机/异常）。

## 音频硬性要求（不可自行简化）

- **512→480 多相 sinc 重采样必须保留**（`SPK_RESAMPLE=1`）。BL616 就是这么做的，不能用 1:1 直通替代；
  即使观察到 `elem ≈ 93/s`（非 100/s）也不得以此为由删除重采样。
- 重采样与编码必须在**同一个任务**内连续执行（BL616 结构）。
- 大缓冲（≥1 KB）不得放任务栈上：`audio_src` 栈仅 4 KB。
- 所有 BT 输出包由 BT 层统一填 CRC（`fill_output_report_checksum`），业务层不要重复计算。

## 相关文档

| 文档 | 内容 |
|---|---|
| `doc/bl616_to_ac7925b_port_checklist.md` | 移植总体清单；§13 为扬声器链路排查记录 |
| `doc/ds_mode_bl616_alignment.md` | **DS 模式与 BL616 的逐项差异、优先级待办** |
| `tools/build_opus_nolto.ps1` | 非 LTO 版 libopus 重建脚本（当前不使用，见文档 §13.3） |

## 硬件事实（不要改动）

- 板子 V1：8 MB flash（GD25Q64）+ **8 MB DDR**；DDR 里跑代码与堆，片内 ram0 只放数据/BSS；
- 电源键 `IO_PORTC_09`、状态灯 `IO_PORTD_14`、FM8625H `IO_PORTA_14`；
- 调试串口 UART0（PB00/PB01）@115200。

## 救砖方式

板子无法启动时：**拔 USB → 按住电源键 → 插 USB → 保持 10 秒**，此时枚举为 `WL83 UBOOT1.00` U 盘（uboot 模式），
用 `sdk\cpu\wl83\tools\download.bat` 可重新烧录。BootROM 模式（Jieli 专有 USB 设备，非 U 盘）才需要担心 uboot 损坏。
