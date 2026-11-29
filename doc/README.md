# 文档索引

本目录收录 DS5 Dongle（AC7925B / WL83）移植过程中的调查记录与结论。
**按"想了解什么"查表**，每篇都标注了适用场景。

## 一、先读这两篇

| 文档 | 内容 | 什么时候读 |
|---|---|---|
| [`../sdk/apps/ds5dongle/README.md`](../sdk/apps/ds5dongle/README.md) | 工程总览：功能状态、编译烧录、目录结构、关键配置、工程约束 | **第一次接触本项目** |
| [`pairing_flow.md`](pairing_flow.md) | **配对与重连流程图**：开机/新配对/回连/断开恢复/电源键/黑名单 + 实测时序 | 改配对逻辑或排查"连不上"前必读 |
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

## 四、当前结论速记（`v16.0` / main）

### 模式切换：热重枚举（重点）

`PS+左 = DS`、`PS+右 = GIP`，存 NV 后**只重枚举 USB**（`usb_pause(1)` + `usb_start(1,0)`，约 0.3 s）：

- **不整机复位、BT 链路不断**，手柄不掉线、不关机、无需重按 PS；
- 前提：DS 与 GIP 必须**同速**（现为都全速，`DS5_FORCE_FS=1`），否则重枚举后速度无法重协商；
- 关键细节：`usb_pause()` 的端口参数**必须是 1**（传 0 会 `div0_err`）；
- 完整结论与实测时序：`audio_pipeline_conclusions.md` §11.16。

### DS 模式

250 / 500 / 1000 / 实时四档均实测通过（全速，`sof/s=1000`）；音频、麦克风（包长 196）、震动、灯效、电量完整。
与 BL616 的差异见 `ds_mode_bl616_alignment.md`。

### GIP 模式

厂商 GIP + ISO 音频：音频输出、**麦克风上行**、震动、~500 Hz 输入全部通过。
麦克风要点见 `sdk/apps/ds5dongle/README.md` 的“GIP 麦克风要点”与
`audio_pipeline_conclusions.md` §11.14。

**发送上下文黑名单**（都会破坏 ISO 音频）：USB 中断、btstack 回调、`delay_us` 忙等任务。
**BL616 的“音频直发绕过 FIFO”不可照搬**：本平台触发 `btprofile: qfull`。

### 已作废的旧结论（不要再引用）

| 旧结论 | 现状 |
|---|---|
| “快速重枚举（不重启）不可行”（§11.8） | ❌ 作废：当年 `usb_pause(0)` 端口写错 + HS→FS 速度变化；现已实现并验证 |
| “DS 必须高速，全速下麦克风音量小”（§11.9） | ❌ 作废：真因是包长 192 无余量，补到 196 后正常 |
| “切模式后手柄约 5 s 关机、需重按 PS”（§11.13） | ❌ 热切换下不断链，问题不存在 |

### 分支与标签

| 分支 | 用途 |
|---|---|
| `main` | 主线（当前 `v16.0` = `exp/full-speed` 已合并） |
| `exp/full-speed` | 全速 + 热切换实验分支（与 main 同提交） |

历史标签：`v15.x`（热切换实验）、`v13.x`（复位切换）、`v12.x`（全速探索）。
