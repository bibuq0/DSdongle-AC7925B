# 文档索引

本目录收录 DS5 Dongle（AC7925B / WL83）移植过程中的调查记录与结论。
**按"想了解什么"查表**，每篇都标注了适用场景。

## 一、先读这两篇

| 文档 | 内容 | 什么时候读 |
|---|---|---|
| [`../sdk/apps/ds5dongle/README.md`](../sdk/apps/ds5dongle/README.md) | 工程总览：功能状态、编译烧录、目录结构、关键配置、工程约束 | **第一次接触本项目** |
| [`audio_pipeline_conclusions.md`](audio_pipeline_conclusions.md) | 音频链路全部结论；**§11 是 GIP 模式的完整定论**（含"哪些发送上下文会断音频"实测表、500 Hz 实现方式） | 改音频/输入/震动前**必读** |

## 二、移植与实现

| 文档 | 内容 | 什么时候读 |
|---|---|---|
| [`bl616_to_ac7925b_port_checklist.md`](bl616_to_ac7925b_port_checklist.md) | 移植总体清单：逐模块对照 BL616、平台需自研的部分、§13 扬声器链路排查记录 | 想知道"哪些照搬、哪些自研" |
| [`ds_mode_bl616_alignment.md`](ds_mode_bl616_alignment.md) | **DS 模式**与 BL616 的逐项差异、有意偏离的原因、优先级待办 | 改 DS 模式行为前 |
| [`opus_vendor_optimization_analysis.md`](opus_vendor_optimization_analysis.md) | 杰理 Opus 静态库的优化分析（是否值得自行编译） | 关心编码性能/稳定性 |
| [`ac7925b_proprietary_24g_investigation.md`](ac7925b_proprietary_24g_investigation.md) | AC7925B 兼容 nRF24L01 / 专有 2.4 GHz 鼠标手柄的可行性调查 | 想做 2.4G 接收 |

## 三、平台限制与求助材料

| 文档 | 内容 | 什么时候读 |
|---|---|---|
| [`jieli_iso_in_question.md`](jieli_iso_in_question.md) | 设备模式 ISO IN 除零的**完整答案**（§8）：ep 参数不能带 DIR 位 + `0x39` 开麦位；含正确调用序列 | 维护 GIP 麦克风 / ISO IN |
| [`isd_download_device_detection_analysis.md`](isd_download_device_detection_analysis.md) | 本机 `isd_download` 识别不到设备的原因与排查 | 烧录失败 |

## 四、当前结论速记

### GIP 模式（基线提交 `941bc4d`）

| 功能 | 状态 |
|---|---|
| 枚举 / 按键 / XInput | ✅ |
| 扬声器 | ✅ 有声 |
| 回报率 | ✅ ~500 Hz（`sys_usec_timer_add` 2 ms，任务上下文） |
| 震动 | ⚠️ 可用但偏顿（10–25 ms） |
| 麦克风上行 | ❌ SDK 限制 |

**发送上下文黑名单**（都会破坏 ISO 音频）：USB 中断、btstack 回调、`delay_us` 忙等任务。
**BL616 的"音频直发绕过 FIFO"不可照搬**：本平台触发 `btprofile: qfull`。

### DS 模式

250 / 500 / 1000 / 实时四档均实测通过；音频、麦克风、震动、灯效、电量完整。
与 BL616 的差异见 `ds_mode_bl616_alignment.md`。

### GIP 模式（定版 2026-11-29）

厂商 GIP + ISO 音频：音频输出、**麦克风上行**、震动、~500 Hz 输入全部通过。
麦克风要点见 `sdk/apps/ds5dongle/README.md` 的"GIP 麦克风要点"与
`audio_pipeline_conclusions.md` §11.14。

### 分支

| 分支 | 用途 |
|---|---|
| `main` | 主线（当前定版 `e16fb7b`，tag `v9.5`） |
| `backup/gip-experiments` | 2026-11-28 所有 GIP 实验（含失败方案），供对照取回 |
