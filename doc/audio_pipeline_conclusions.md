# 音频链路排查结论（2026-11-27 补充）

> **当前定版速览（`v16.0`，main）**
>
> - DS 与 GIP **都走全速**（`DS5_FORCE_FS=1`），DS `sof/s=1000`、GIP 500 Hz；
> - **模式切换为热重枚举**（`usb_pause(1)` + `usb_start(1,0)`，约 0.3 s），**不整机复位、手柄不断连** → 见 §11.16；
> - DS 麦克风在全速下**音量正常**（关键是 `MIC_FRAME_LEN=196`）→ §11.9 的旧结论作废；
> - 以下 §11.8 / §11.9 / §11.13 是**历史记录**，结论已被 §11.16 推翻，保留仅供追溯。


## 1. 串口日志会造成 30 ms 音频空档（硬约束）

实测证据：每次 `39 gap 30ms` 都紧跟一条串口打印（`[UART_CMD]HB`、`RX ...`、`enc ...`）。
115200 波特率下一条日志需数毫秒，串口发送期间音频链路被打断，表现为"停顿一下 + 爆音"。

**结论：音频流运行时禁止周期性串口打印。**
- `ds5_audio.c`：`AUDIO_VERBOSE_LOG` 默认 **0**（排查时改 1）；
- `uart_cmd.c`：`UART_CMD_HB_LOG` 默认 **0**；
- 关闭后 `39 gap max` 从"几乎每次 30 ms"降到"基本 20 ms（= 正常 21.3 ms 周期）"，停顿基本消失。

## 2. 音频缓冲长度（0x91 头的 AudioBufferLength）

- 宏：`ds5_report.c` 的 **`DS5_AUDIO_BUF_LEN`**，默认 **56**；
- 实测 96 与 56 差别不大，**48–56 为最优区间**，不建议再往上调；
- 该字段影响手柄侧抖动缓冲深度，不是越大越好。

## 3. 已确认无效的方向（不必再试）

| 尝试 | 结果 |
|---|---|
| 编码任务优先级高于收数任务 | USB 收数被饿死：`in` 47712→38600 fr/s，反而更差 |
| 关闭 512→480 重采样（1:1 直通） | 违反 BL616 结构，且音质异常；重采样必须保留 |
| 提高 `complexity` 消除嘶声 | 无效，真正原因是 0x39 缺 CRC/结构错 |
| 提升缓冲长度到 96 | 与 56 无明显差异 |

## 4. 当前稳定基线

```
320 MHz / complexity 3 / 160 kbps VBR / FULLBAND / prediction off
512→480 多相 sinc（重采样与编码同任务）
0x39：头 0x91 + 触觉 0xD2×2 + 扬声器 0xD3×2 + CRC32（BT 层统一填）
DS5_AUDIO_BUF_LEN = 56
AUDIO_VERBOSE_LOG = 0、UART_CMD_HB_LOG = 0
```

## 5. 暂停音乐时的轻微底噪（2026-11-27）

现象：音乐播放中听不到；**暂停后**能听到很小的持续噪声。

判断：
- 音频通路（0x39 持续发送）期间，手柄扬声器功放/量化底噪始终存在，只是**播放时被音乐掩蔽**；
- 暂停时主机仍保持流打开并送数字静音，我们照常编码发送，通路不关闭 → 底噪暴露出来；
- 把 Windows 音量拉到 0 就听不到，符合“功放底噪随音量缩放”的特征，而不是我们送出了噪声数据；
- `SPK_TAIL_CYCLES` 提到 10 无改善（已验证），已回退为 3（与 BL616 一致）。

结论：属于 DS5 BT 音频通路的固有底噪，不是数据通路 bug。
若需要"暂停即静音"，可做**空闲静音**：连续 N 个周期检测到数字静音时临时把
`VolumeSpeaker` 置 0（或有声时恢复），代价是恢复播放时可能有极短淡入。当前不做。

## 6. 音量 / 静音 / USB 枚举门控（2026-11-27 收尾）

### 6.1 USB 枚举门控（对齐 BL616）
- 不再开机即枚举：只在手柄连上（收到 0x31 控制报文 `0x20`）后 `usb_start()`；
- 手柄断开后**延迟 10 s** 才 `usb_pause()`，期间重连则取消（BL616 `USB_DEFERRED_DISC_US`）；
- 枚举后**吞掉主机前 5 个初始输出帧**（`DS5_STEALTH_FRAMES`），避免 Windows/Steam 的初始
  LED/音量覆盖我们的 primer（BL616 `stealth_hold_output`）。

### 6.2 音量
- 映射：自适应主机两种格式（0–100 百分比 / 1–256 dB），dB 按 **dB+100** 换算、上限 127
  （对齐 BL616 `usbd_audio_set_volume`）；
- 默认音量 `DS5_DEFAULT_SPK_VOL = 100`（对齐 BL616 `CFG_DEFAULT_SPEAKER_VOLUME`）；
- **primer 必须带音量**：连接时下发一次，`USB_AUDIO_PLAY_OPEN` 时再下发一次。
  只发连接那一次不够——手柄可能保留旧固件写入的 0，表现为"开流无声、动一下滑块才有声"。
- 麦克风：`AllowMicVolume = 0`，增益/降噪交还手柄（BL616 同样不覆写）。

### 6.3 静音
- SDK `uac.c` 增加弱回调 `uac_mute_event_cb(usb_id, mute)`，应用侧实现
  `ds5_state_set_mute()`，下发 `MuteControl`（`AllowAudioMute` + `SpeakerMute`/`HeadphoneMute`）；
- 实测：Windows 静音 → 手柄立刻静音，取消恢复。

### 6.4 已确认的实测结论
| 项 | 结果 |
|---|---|
| 1ch 编码（无耳麦） | `enc avg` 3.4 → **1.7–2.3 ms** |
| 0x39 后不再逐包补发 0x31 | 省约 3.7 KB/s BT 流量，音量/灯效不受影响 |
| 音频运行期串口打印 | **必然造成 30 ms 空档** → release 必须关（`AUDIO_VERBOSE_LOG=0`、`UART_CMD_HB_LOG=0`、`BT_TX_LAT_LOG=0`） |

## 7. "同样 100 比 BL616 更响"的根因：NoiseCancelEnable（2026-11-27）

**根因：我们在 0x31 的 AudioControl 段里多开了 `NoiseCancelEnable`(bit3)。**

| | AudioControl 字节 | 结果 |
|---|---|---|
| 我们（改前） | `AllowAudioControl=1` 且 `NoiseCancelEnable=1` | 手柄 DSP 走降噪处理通路，扬声器输出被额外提升 → 同档位更响 |
| BL616 | `AllowAudioControl=1`，AudioControl 字节整字节 **0** | 直通通路，音量即标准 100 |
| 我们（改后） | `NoiseCancelEnable=0` | 与 BL616 听感一致 ✅ |

排查中已逐项排除：编码带宽（FULLBAND/SWB 对比）、`SpeakerCompPreGain`（0 与 1 对比）、
扬声器/耳机通路标签（强制 0xD3 对比）、重采样滤波器直流增益（实测 1.000）、下混增益（与 BL616 同 `(L+R)>>1`）。

**教训：**
- 音量不要用百分比缩放去"修"：DS5 音量字节非线性（有效区间 0x3D–0x64），除以 2 会掉进很陡的低段
  （实测"拉满反而很小"），正确做法是对齐开关位。
- `AudioControl` 子开关（MicSelect/EchoCancel/NoiseCancel/InputPath/OutputPath）**默认应保持 0**，
  与 BL616 一致；只有确知需要时才打开。

## 9. USB 输入上报回报率（2026-11-28）

### 9.1 四档设计（对齐 BL616 的 polling rate）
`app_config.h` 的 `DS5_POLL_RATE_DEFAULT`：

| 值 | 档位 | HS bInterval | 节拍 |
|---|---|---|---|
| 0 | 250 Hz（默认，同 BL616） | 5 (2ms) | 每 32 个 SOF |
| 1 | 500 Hz | 4 (1ms) | 每 16 个 SOF |
| 2 | 1000 Hz | 3 (0.5ms) | 每 8 个 SOF |
| 3 | 实时（跟随手柄 BT，实测 750–800） | 3 (0.5ms) | 输入驱动 |

### 9.2 关键实现点（踩过的坑）
| 问题 | 结论 |
|---|---|
| 用 `sys_timer` 做节拍 | 其周期与 `sys_timer_get_ms()` 共用同一时基，实际比墙钟快约 1.2 倍 → 250Hz 变 ~300Hz，且自校准测不出偏差 |
| 用 SOF 做节拍 | ✅ 正确：SOF 由主机产生（HS 8000/s），实测 `sof/s=8000` |
| 只调 `usb_g_set_sof_hander()` | ❌ 无效，必须同时 `usb_sof_isr_reg()` 打开 SOF 中断 |
| SOF 中断里 `os_sem_post()` | ❌ 跨核不可靠（前十几秒正常，之后任务收不到唤醒 → 掉到 100Hz 超时兜底） |
| 忙等 `delay_us(200)` | ✅ 1000Hz 能到 995；换成 1ms 定时器唤醒反而只有 ~800（唤醒粒度不够） |
| 端点忙时等 10ms 信号量 | ❌ 一旦主机晚取一次包就塌成 10ms 周期（500Hz 掉到 100）→ 改 `delay_us(100)` 轮询，立刻恢复 |

### 9.3 实测结果
| 档位 | 设备侧 | 主机侧（网站） |
|---|---|---|
| 250 | 250 | 250 |
| 500 | 497–499 | ~500 |
| 1000 | 989–995 | 1000 |
| 实时 | 空闲 700–740；只开麦 480–640；只开扬声器 ~600；两者同开 ~480 | 同步跟随 |

### 9.4 已知限制：麦克风开关与回报率
- 开麦时回报率略降属正常（USB 带宽/CPU 让给音频）；
- Windows"取消勾选麦克风/停止录音"**不会把 UAC alt setting 切回 0**，SDK 因此不产生
  `USB_AUDIO_MIC_CLOSE`，主机侧带宽不释放，回报率可能停在低位；
- 已对齐 BL616 的做法：`MIC_CLOSE` 到来时卸载 `uac_mic_tx_handler`、停止麦克风上报；
- 真正"关闭流"（退出录音程序 / 切换设备）时该路径生效；若主机始终不关流，属主机行为，设备侧无法感知。

## 10. 麦克风开关与"有效回报率"（2026-11-28 定案）

### 10.1 现象
- 开麦后"有效回报率"（= 手柄 BT 上报输入的实际速率）掉到 ~600；
- 关麦后**不恢复**，必须开关一次扬声器才回到 750–800；
- 接收器上传速率始终 ~1000（设备侧没问题）。

### 10.2 根因
关麦时我们只改了 `0x39` 头部的麦克风位（0x7F→0x7E），**从未下发 `0x32` 麦克风状态包(off)**。
手柄因此继续推送麦克风 Opus 帧，BT 上行带宽一直被占用，控制器只能以 ~600Hz 上报输入。

BL616 的做法是 `mic_status_pending` → 每周期按 `mic_enabled` 下发 `0x32` 状态包。

### 10.3 修复
`USB_AUDIO_MIC_CLOSE` 时补上 `ds5_bt_mic_status(0)`（`5e15307`）。实测：
串口出现 `DS5 mic status -> 0`，关麦后有效回报率恢复 750–800，无需再动扬声器。

### 10.4 固定档位的数值为什么浮动
| 原因 | 影响 |
|---|---|
| 按 1 秒窗口统计、与 USB 帧边界不对齐 | ±1–2 帧 |
| 端点忙时丢旧帧（不排队，保证最新数据） | 1000 档偶发少 1 帧，下一窗口补上 |
| 主机侧测量基于完成中断时间戳 | 受系统调度影响 |

长期平均准确：SOF 8000 按 32/16/8 整数分频 = 250/500/1000，不会累积漂移。
实测：250 档 249–250、500 档 496–499、1000 档 980–996。

## 11. GIP 模式（Xbox One/Series）实测记录（2026-11-28）

### 11.1 结论摘要
| 项 | 状态 |
|---|---|
| GIP 枚举 / announce / descriptor / 按键 | 正常 |
| 厂商 ISO 扬声器 | 依赖发送路径，见 11.3 |
| 震动 | 正常（状态包限速 25ms + 队列丢最旧） |
| 麦克风 ISO IN | 仍缺（SDK usb_g_iso_write 对非音频类 ISO IN 除零） |
| 回报率 | 见 11.4 |

### 11.2 关键修复
- bt.c：中断队列满时**丢最旧**（对齐 BL616 bt_hid_host.c 的“FIFO full: drop oldest frame”）。
  之前 push 失败直接返回，0x31 震动包把 10 深队列占满后 0x39 音频包被丢弃，
  表现为 audio 计数在涨但手柄不出声。
- usb.c：屏蔽 gip.c 里每条 0x09 的 log_debug（115200 串口刷屏会拖垮主循环）。

### 11.3 发送路径与音频的耦合（重要）
同一时刻只能有**一条** GIP 输入发送路径，否则并发进 USB 栈会破坏 ISO OUT 接收
（症状：audio 字节仍增长但扬声器无声）。已验证的三种写法：

| 写法 | 结果 |
|---|---|
| tick 驱动（sys_timer 最小 10ms，实测 100/s） | 音频正常，速率 ~100 |
| IN 完成中断链式 + 2ms 限速 | 音频正常，速率 ~170 |
| 中断链式 + BT 报告回调双路径 | 音频损坏，速率反而 90–100（hid 长期为 0） |

### 11.4 回报率上限
- GIP 驱动理论上限 **500Hz**（用户确认），超过会破坏驱动；
- 链式 + 2ms 限速实测 ~170，说明主机实际轮询约 5.8ms，**限速不是瓶颈**；
- 下一步验证方向：GIP IN 端点描述符 bInterval（custom_hid.c 中 GIP 描述符现为 1），
  以及 hid 长期为 0 的原因（端点未被主机取走）。

### 11.5 追加结论（2026-11-28 晚）

| 实验 | 结果 |
|---|---|
| 发送放在 IN 完成中断里 | **音频全断**（PCM 仍在收、手柄无声），速率也只有 20/s |
| 发送放在 2kHz `delay_us(500)` 空转任务里 | **音频全断**（`delay_us` 会长时间关中断，拖死 ISO OUT），速率 110/s |
| 发送放在 `sys_timer` 10ms 回调（任务上下文，不关中断） | **音频正常**，速率 100/s |

补充事实：
- Jieli SDK 的 `task_create(func, priv, "name")` 要求任务名先在 `app_main.c` 的
  `task_info_table` 登记（栈/优先级/绑核），否则**静默失败**（表现为任务体从不执行）；
- 已登记 `{"gip_input", 9, 512, 0, NULL, 1}`，任务代码保留但当前不创建；
- GIP 输入速率受**主机轮询**限制（本机实测 ~110/s），即使端点是 bInterval=1；
  因此 100Hz 的 tick 驱动与 500Hz 目标差距主要不在我方发送能力。

待办（GIP 收尾）：
1. 用非阻塞方案提升输入速率：SOF 计数（8000/s 时基）+ `sys_timer` 任务投递，
   避免任何会关中断的忙等；
2. 核对 GIP IN 端点描述符 `bInterval` 是否被主机按 4ms/8ms 使用；
3. GIP 麦克风 ISO IN 仍受 SDK `usb_g_iso_write()` 除零限制。

### 11.6 GIP 速率与音频的最终定论（2026-11-28 收尾）

| 实验 | 数据 | 结论 |
|---|---|---|
| GIP IN 端点 `bInterval` 1 → 4 | `in=` 仍 ~100/s | **主机（xboxgip）不按描述符 bInterval 节流**，改它无效 |
| GIP 模式注册 SOF 中断（`usb_g_set_sof_hander` + `usb_sof_isr_reg`） | `sof=0` 全程为 0 | 该注册在 GIP 全速形态下不生效（与 DS 模式路径不同） |
| 2 kHz `delay_us(500)` 空转任务发送 | 音频全断 | `delay_us()` 长时间关中断，拖死 ISO OUT |
| IN 完成中断里发送 | 音频全断，且仅 20/s | 中断里不能进 USB 发送 |
| `sys_timer` 10ms 回调（任务上下文）发送 | **音频正常**，~100/s | 当前采用 |

结论：
- GIP 可用状态 = 枚举 / 按键 / 震动 / **扬声器有声** / 输入 ~100Hz；
- 输入速率上限由主机驱动决定（本机 ~110/s），与我们的发送能力无关（`fail` 不增长）；
- 想进一步提升需对照真机 XGIP 描述符做接口/报告结构对齐，属独立课题；
- GIP 麦克风 ISO IN 仍受 SDK `usb_g_iso_write()` 除零限制。

### 11.7 GIP 基线定版（941bc4d）：有声 + 500Hz

**基线提交：`941bc4d`** —— `sys_usec_timer_add(NULL, gip_us_cb, 2000, 0, 0)`
（2ms = 500Hz，任务上下文回调）。

实测：扬声器有声、`in=` 约 500/s、枚举/按键/摇杆/震动均可用。

#### 发送上下文实验汇总（全部实测）

| 发送方式/上下文 | 音频 | 备注 |
|---|---|---|
| USB IN 完成中断 | ❌ 断流 | 速率也只有 ~20/s |
| btstack 回调（GIP RX 里直接发） | ❌ 断流 | 与速率无关（10/s 也断） |
| `delay_us` 忙等任务（500µs/200µs） | ❌ 断流 | `delay_us` 长时间关中断，拖死 ISO OUT |
| `sys_timer` 10ms 回调 | ✅ 有声 | 只能到 ~110Hz |
| **`sys_usec_timer_add` 2ms + call_in_irq=0** | ✅ **有声** | **500Hz 达标，当前基线** |

#### 震动相关实验

| 方式 | 结果 |
|---|---|
| 25ms 合并 + tick 下发（当前基线） | ✅ 有声；震动有延迟、不连续 |
| `gip_out_cb` 里直发（5ms 下限） | ❌ 无声 |
| 微秒定时器回调里发 | ❌ 无声 |
| 与输入同节拍（2ms）发 | ❌ 无声 + 卡顿 |
| 10ms 限速 + tick | ❌ 该轮实测仍无声（环境状态已漂移，结论待重测） |

震动跟手为**已知限制**，后续在保音频前提下单独调（方向：只发变化值 + 20–30ms 间隔）。

#### 对照 BL616 的差异（结论）

BL616 用 TinyUSB + 自有 L2CAP 流控，可以在 btstack 回调/逐帧发送；杰理这套栈只容忍
**`sys_timer`/`sys_usec_timer` 任务上下文、低频发送**，其余上下文会破坏 ISO OUT 收包。

尝试"音频 0x39 直发 L2CAP 绕过 FIFO"（对齐 BL616）→ 触发 `btprofile: qfull: 4, 4`，
音频与震动同时坏，**已回退**。BL616 的直发依赖其自有流控，此平台不成立。

#### 分支管理

- 基线：`941bc4d`
- 全部实验：`backup/gip-experiments`

### 11.8 最终定版（v2.0）：全速统一 + 复位切换

**架构决定：整个工程统一全速（FS）**，DS 与 GIP 共用同一 USB 速度。

| 项 | 结论 |
|---|---|
| DS 模式速度 | 全速（`sof/s=1000`），bInterval = 4 / 2 / 1（250 / 500 / 1000 Hz） |
| GIP 模式速度 | 全速（强制，音频要求） |
| 切换方式 | ~~`PS+右=GIP`、`PS+左=DS`；存 NV → 断开手柄 BT → `cpu_reset()`~~ **作废（现为热重枚举，见 §11.16）** |
| 手柄表现 | 切换时手柄掉线，需重按 PS 重连（与 BL616 一致） |
| GIP 喇叭 | 音频流开始 + 主机音量变化时下发音量状态（对齐 BL616 的 audio_open/set_volume） |

#### 快速重枚举（不重启）已被证伪

> **2026-11-29 修正：本节结论作废**（端口写错 + 速度变化），详见 §11.16。


尝试 `usb_pause()` + `usb_start()` 原地重枚举切换模式，会导致：

1. 重枚举后 USB 掉回**全速**（HS 无法重新协商）；
2. DS 模式出现 `HID report data size mismatch: 0`；
3. **DS→GIP 切换时 CPU 异常崩溃**：`axi read reserved memory`（HSB 访存错误），
   与代码中原有注释"重复 usb_device_mode 会导致 USB 栈内部除零/崩溃"一致。

因此 **模式切换必须整机复位**，代价是约 5 秒启动时间。

#### 全速下的能力边界

- 全速帧 = 1 ms → 回报率上限 **1000 Hz**，DS 三档（250/500/1000）全部可达；
- 音频：48 kHz 立体声 16 bit ≈ 192 KB/s，远低于全速等时端点上限，无压力。

### 11.9 速度与麦克风：DS 必须高速（v2.4 结论，**已作废**）

> **2026-11-29 修正：全速下 DS 麦克风音量已正常**。
> 当年“全速音量变小”的真正原因是麦克风等时端点包长只给了 192 字节
> （没有样本余量），补到 `MIC_FRAME_LEN=196` 后全速音量正常。
> 以下内容保留为历史记录。


**DS 模式走高速（HS），GIP 模式走全速（FS）。** 两模式速度不同没有问题——
模式切换本来就是"存 NV → 断手柄 → 整机复位"，每次都会重新枚举。

| 配置 | DS 麦克风 |
|---|---|
| DS = 高速 | ✅ 音量正常（默认就很大） |
| DS = 全速（曾做过"全速统一"实验） | ❌ 音量明显变小，Windows 滑条也救不回来 |

原因：麦克风走 UAC 等时上行，高速每毫秒的等时载荷容量远大于全速；
改成全速后每帧可承载的采样数变少，主机侧拿到的流不完整，有效电平被拉低。

#### 一并排除的两个"疑似原因"

1. **`AllowMicVolume` / `VolumeMic`**：关闭/打开该字段对音量影响很小，
   不是本次问题的原因（该字段历史上一度被关闭用于降噪，见 `a642f69`）。
2. **耳机/喇叭音量耦合**：BL616 运行时同样是 `state_mgr_set_volume(vol, vol)`，
   两边行为一致，属 DS5 语义而非缺陷。

> 教训：不要为了"结构统一"改 USB 速度。速度是音频链路的硬约束：
> DS（UAC 双向）需要高速带宽，GIP（厂商 ISO）必须全速（否则音频节拍 ÷1000）。

### 11.12 定版结论（v5.0，基线提交 `2da31d4`）

交付基线：`2da31d4`（v3.3）——**所有 HID 中断包优先直发 L2CAP，震动由 2 ms 定时器下发**。

#### 震动最终参数

| 项 | 值 | 说明 |
|---|---|---|
| 发送位置 | `sys_usec_timer` 2 ms 回调（任务上下文） | 中断/btstack 回调里发送会破坏 ISO 音频 |
| 发送间隔 | 4 ms（≈250 Hz） | 对齐主机 XInput 报告节奏 |
| 触发条件 | 马达值变化 | 不做 25 ms 合并（合并会造成延迟感） |
| 马达值 | `data[3]`=左、`data[4]`=右（GIP 0x09 包） | 与 BL616 的 strong/weak 映射一致 |
| flags0 | `UseRumbleNotHaptics`（HAPTICS_SELECT） | 用马达而非音频触觉 |
| flags2（字节38） | `EnableImprovedRumbleEmulation` | 改进版仿真，不需要减半 |
| 不发送 | `EnableRumbleEmulation` | 旧仿真，会使幅度偏大/双重缩放 |

三个标志的含义（实测对照）：

| 组合 | 幅度 | 平滑度 |
|---|---|---|
| 仅 `EnableRumbleEmulation` | 偏大 | 一般 |
| `EnableRumbleEmulation` + improved | 偏小（双重缩放） | 好 |
| **`HapticsSelect` + improved（本版）** | 接近 BL616 | 好 |

> 注：BL616 的 `ds5_build_bt_output()` 只置 `0x01`(compatibleVibration)；它没有 improved 概念。
> 本工程选择 `HapticsSelect + improved` 是因为实测幅度与平滑度都更接近手柄原生表现，属**有意偏离**，已登记于此。

#### 音频

- 0x39（547 B）**直发 L2CAP**，不经 10 深队列（对齐 BL616 `bt_hid_host.c`）；
- 0x31（78 B）也优先直发，链路忙时回退入队（队列满丢最旧）；
- 512→480 重采样保留，不可删。

#### 测试规程（教训）

之前多轮"震动卡顿"的结论互相矛盾，最终确认是**调试串口适配器干扰**：

1. 测震动/音频时**拔掉串口适配器**；需要日志时再插，看完即拔；
2. 时序/抖动类现象必须"有串口 / 无串口"各测一次才能下结论；
3. 已实测平滑的版本：v3.3(`2da31d4`)、v3.8(`30e2a31`)、v4.2(`41bc5e9`)。

#### 版本历史（震动相关）

| Tag | 提交 | 关键改动 | 状态 |
|---|---|---|---|
| v3.1 | `4289877` | 4 ms 定发 | 平滑（串口未干扰时） |
| v3.2 | `abcba4a` | 只留 HapticsSelect+Improved | 幅度对齐 |
| v3.3 | `2da31d4` | 全包直发 L2CAP | **交付基线** |
| v3.6–v3.8 | — | 滚动 payload、OUT 直发 | 平滑 |
| v4.0–v4.2 | — | 全 0x31 统一震动值 | 平滑（非必需） |

### 11.13 模式切换后手柄关机慢（约 5 s）——已穷举（**已被热切换取代**）

> **2026-11-29：热切换方案下根本不断链，本节问题不再存在**（见 §11.16）。
> 旧“等 5 s 关机 / 需重按 PS”的现象，是调用 `USER_CTRL_POWER_OFF`
> 真断开手柄才会出现；不发断开命令时手柄只是保持开机等待。


现象：GIP/DS 切换会整机复位（必须），手柄随之掉线，但**灯光/电源约 5 秒后才关闭**；
BL616 同类操作约 1 秒。切换功能本身正常，仅观感/等待时间差。

尝试过且均无效的方案（全部实测）：

| 方案 | 结果 |
|---|---|
| `USER_CTRL_DISCONNECTION_HCI`（协议层断开） | 5 s |
| 停发闸门（丢弃 0x39/0x31）+ 关可连接扫描 | 5 s |
| 延迟复位 / 两段定时器 / 常驻定时器服务（避免阻塞 BT 任务） | 5 s |
| `USER_CTRL_DETACH`（底层断开、跳过协议栈） | 5 s |
| `bt_emitter_cmd_prepare` + DETACH（主叫路径） | 5 s |
| `bt_set_super_timeout_value(1000)`（缩短链路监督超时） | 5 s |
| 开机定向回连（`USER_CTRL_START_CONNEC_VIA_ADDR`） | 无效（手柄已关机，无法被连接） |

结论：

1. 杰理这套栈在应用层**发不出**有效的 HCI Disconnect（BL616 用 Zephyr `bt_conn_disconnect()` 才做到）；
2. 5 s 也**不是**链路监督超时（改成 1 s 无变化），而是**手柄固件自己的关机倒计时**，主机侧无接口可改；
3. 因此"切换后等待约 5 秒 + 重按 PS"是本平台的能力边界，非缺陷。

> 后续若要继续，只能走 SDK 内部（拿 ACL 句柄后调 `lmp_hci_disconnect(handle, 0x13)`），
> 需要逆向 btstack 内部结构，风险与收益不匹配，暂不进行。

### 11.14 GIP 模式麦克风上行（已解决）

| 问题 | 根因 | 修法 |
|---|---|---|
| 一调 `usb_g_iso_write()` 就 div0 复位 | ep 参数传了 `0x83`（带 DIR 位），库内当数组下标越界 | 改传 `0x83 & 0x0F = 3`（与 SDK `MIC_ISO_EP_IN` 一致） |
| 麦克风只推约 2 秒即停 | `0x39` 音频头 `pkt[4]` 固定 0x7E（关麦）；GIP 无 UAC 事件去置位 | `gip_audio_set_alt(1)` 调 `ds5_report_set_mic_enabled(1)`（0x7F）+ `ds5_bt_mic_status(1)` |
| 噪音 | 48k→24k 用 2 点盒式平均，抗混叠太弱 | 改 5 抽头 FIR `[1,3,4,3,1]/12` |

验证：`MIC frames=100 len=71` 每秒持续；`micunder` <1%；Windows 录音人声清晰。

#### 11.13.1 补充：GitHub/官方资料的最后两条路径也已排除（2026-11-29）

| 做法 | 依据 | 结果 |
|---|---|---|
| `bt_cmd_prepare(USER_CTRL_DISCONNECTION_HCI, 0, NULL)`（断开**全部**，官方文档与多个 AC69/AC79 案例的标准写法） | 杰理蓝牙应用文档、社区示例 | **仍 5 秒** |
| 断开前先停流（停 0x39/0x31 + 60 ms 排空）再断开 | 官方 FAQ：播放音乐时主动断开需先停解码，否则命令不生效/卡死 | **仍 5 秒**；且该"发送闸门"若在复位前未清除，会让正式版表现为"切换失败"（BT 发送被永久静音），已回退 |

**最终结论**：DS5 手柄在链路消失后约 5 秒关机是**手柄固件行为**；杰理这套 BT 栈在应用层
（`USER_CTRL_DISCONNECTION_HCI` / `USER_CTRL_DETACH` / `bt_emitter_cmd_prepare` /
`bt_set_super_timeout_value` / `lmp_hci_disconnect`）均无法让断开命令真正发到空中。
BL616 能做到，是因为 Zephyr 栈的 `bt_conn_disconnect()` 有完整 HCI 控制权。

> 因此"切换后等约 5 秒 + 重按 PS"是本平台的能力边界。**不要再尝试"停流闸门"类改动**
> ——它带来的是"正式版切换失败"这类更难排查的副作用。

### 11.15 无操作自动关机（对齐 BL616 inactive_time）

| 项 | 实现 |
|---|---|
| 配置 | `DS5_INACTIVE_MINUTES`（`app_config.h`，默认 **30**，`0`=关闭） |
| 活动判定 | 照 BL616 `has_user_activity()`：摇杆出 0x70~0x90、扳机 >5、任意按键 |
| 计时 | 每帧 0x31 比较 `s_act_ms`；音频流活跃（DS 的 UAC 播放 / GIP alt1）时跳过 |
| 超时动作 | **`cpu_reset()`**：BT 链路真正断开，手柄约 5 秒后自行关机 |
| 唤醒 | 按 PS 由手柄发起回连（bond 保留，无需重配） |
| 日志 | `[DS5]inactive timeout = N min`（启动）、`inactive N min -> reboot ...`（触发） |

**为什么用复位而不是断开命令**：
本栈 `USER_CTRL_DISCONNECTION_HCI`（含官方 `0,NULL` 写法）、`USER_CTRL_DETACH`、
`bt_emitter_cmd_prepare`、`lmp_hci_disconnect` 均无法真正断开（§11.13）；
feature `0x08/0x02` 关机命令该手柄也不接受。复位是唯一可靠手段，
代价是 dongle USB 会重新枚举一次。

### 11.16 热切换模式（不整机复位）——已实现并验证（2026-11-29，`v15.0`）

#### 早期"原地重枚举会崩"是误判

当年（以及本轮最初的复测）写的是：

```c
usb_pause(0);      /* 错误：端口 0 */
delay_ms(300);
usb_start(1, 0);
```

结果 `div0_err` -> `system_reset`，于是得出了"杰理 USB 栈不可重入"的结论。

**但本工程的 USB 会话在端口 1**，正确配对是 `usb_pause(1)` + `usb_start(1, 0)`
（`ds5_usb.c` 切换回报率时一直这么用，工作正常）。改正端口后实测：

```
[TEST] usb reinit (port1): pause -> start
usb_pause -> USB_AUDIO_PLAY_CLOSE
usb_start -> controller mode = DS
1 秒内 sof/s 恢复 1000，音频重开，无崩溃、无重启
```

#### 实现

```c
void ds5_mode_switch_now(u8 mode)          /* usb.c */
{
    ds5_mode_cfg_save(mode);
    ds5_usb_gip_mode = (mode == DS5_MODE_GIP);
    usb_pause(1);
    delay_ms(150);
    usb_start(1, 0);                        /* 用新模式重新枚举 */
}
```

`ds5_bt.c` 的 PS+D-pad 直接调用它：**不碰 BT、不 `cpu_reset()`**。
前提是 DS 与 GIP **同速**，因此新增强制全速开关：

```c
#ifndef DS5_FORCE_FS
#define DS5_FORCE_FS   1      /* DS persona 也走全速 */
#endif
```

#### 实测结果（DS5 控制器，`v15.0`）

```
00:00:15.258 PS+dpad -> mode GIP (hot re-enum) -> usb_pause -> usb_start -> GIP 握手完成
00:01:29.314 PS+dpad -> mode DS  (hot re-enum) -> DS, sof/s=1000
00:01:36.366 PS+dpad -> mode GIP (hot re-enum) -> GIP 再次正常
```

| 项 | 结果 |
|---|---|
| 切换耗时 | 约 0.4 秒 |
| BT 链路 | **全程未断**（`MIC frames=100` 持续），手柄不掉线、不关机、无需按 PS |
| 整机复位 | 不需要 |
| 来回切换 | DS->GIP->DS->GIP 三次稳定，无 `div0_err`、无重启 |

#### 切换质量修复（`v15.2`，已验证）

| 项 | 做法 | 结果 |
|---|---|---|
| `btprofile: qfull` | 切换前 `ds5_bt_tx_suspend()` 停 HID 发送，`usb_start()` 后 `resume` | 切换时不再出现 qfull（仅开机初始化时会有 1 行） |
| 跨模式统计延续 | 切换后清零 `gip_in_*` / `g_ds5_audio_rx_bytes` / `gip_sof_cnt` / `gip_log_ms`，新增 `gip_audio_stats_reset()` | 切换后 `GIP st ... in=0 ok=0 audio=0` |
| USB 中断时长 | `usb_pause(1)`前 30 ms 静默，拆掉窗口 150→60 ms | USB 中断 ~0.31 s（音频完全恢复仍 ~1.7 s，属主机重开 UAC 流） |

已知且暂不处理的小瑕疵：DS 模式下也会打印 `GIP st ...`（名字误导）；
`39 gap` 事件会连打两行（n=500 / n=501）。

#### 遗留小项（不影响使用）

1. 切换瞬间出现 1~2 行 `btprofile: qfull`（USB 拆掉期间 HID 写不进去）；
2. GIP 音频/输入统计会延续上一模式的计数，建议后续切换时清零；
3. 切换期间音频中断数百毫秒（`39 gap max` 会记一次大值）。

#### 对旧结论的修正

- §11.8「快速重枚举（不重启）已被证伪」**作废**：当年失败源于端口写错 + HS->FS 速度变化；
- §11.13「切模式手柄关机」是 `USER_CTRL_POWER_OFF` 造成的，热切换方案下根本不断链，问题不存在。

### 11.17 稳定性收尾（v16.3 ~ v16.6，2026-11-29）

#### 11.17.1 周期定时器踩坑（两处）

`sys_timer_add()` 创建的是**周期定时器**，不是一次性。本项目踩了两次：

| 位置 | 原行为 | 后果 | 修法 |
|---|---|---|---|
| `bt_pair_scan_timer()` | 每 4 s 重复执行 | 日志每 4 s 刷 `page-scan window expired` | 进回调先 `sys_timer_del(id); id=0;` |
| `usb_deferred_disc_cb()` | 每 10 s 重复 `usb_pause(1)` | **`axi read reserved memory` 崩溃**（见 11.17.2） | 同上，改一次性 |

#### 11.17.2 `usb_pause()` 不能在定时器回调里调用

现象（v16.2 实测）：手柄断开后延迟 10 s 撤 USB，但定时器周期触发，某一次 `usb_pause(1)`
落在**音频流仍在跑**的时刻 → 音频核继续写已拆掉的 USB → 崩溃：

```
[2-HSB] emu err msg : axi read reserved memory
except at dev : DBG_AXI_M1, sfr addr : 0xfe0000
system_reset...
```

修法两条：

1. 定时器改一次性（见 11.17.1）；
2. `usb_pause` 通过 `os_taskq_post_type("app_core", Q_CALLBACK, ...)` **投递到任务上下文**执行。

#### 11.17.3 `usb_pause()` 是异步生效的

实测：调用 `usb_pause(1)` 之后 **SOF 中断还会继续约 0.7 s**。若立刻 `usb_start()`，
会出现"停/起重叠"的竞态。现在 `usb_pause()` 内部等待 SOF 计数连续 20 ms 不变（最多 300 ms）：

```c
u32 last = ds5_usb_sof_count();
while (quiet_ms < 20 && waited < 300) {
    delay_ms(2); waited += 2;
    if (ds5_usb_sof_count() == last) quiet_ms += 2;
    else { last = ds5_usb_sof_count(); quiet_ms = 0; }
}
```

实测等待约 270 ms，之后 `USB_AUDIO_PLAY_CLOSE` 才出现。

#### 11.17.4 链路看门狗在重连时误踢（v16.4 修）

现象：手柄断开较久后重连，**连上即被踢**：

```
ENCRY_COMPLETE
BT link watchdog: 214550 ms without input, forcing disconnect   ← 用上一会话的时间戳
DISCONNECTION_COMPLETE: 0x16
```

原因：`s_last_input_ms` 与 `s_link_watch_armed` 跨会话残留。
修法：新增 `bt_link_watchdog_reset()`，在 **HID Interrupt 打开**（新会话开始）和
`bt_reset_connection()` 中调用，把基准重置为"现在"并清 armed（等真正收到输入再武装）。

#### 11.17.5 断开后必须重开扫描窗口（对齐 BL616）

窗口定时器改成一次性后，若**只在开机时 arm 一次**，之后每次断开都不会再 inquiry——
只能靠手柄自己 Page 回来。对照 BL616：`scan_fail_count` 在断开时清零并重新开窗。

修法：新增 `bt_arm_scan_window()`，由 `bt_reset_connection()` 调用：

```c
void bt_arm_scan_window(void)
{
    s_scan_fail = 0;
    s_reconn_win = 1;
    if (!bt_pair_scan_timer_id)
        bt_pair_scan_timer_id = sys_timer_add(NULL, bt_pair_scan_timer, DS5_RECONNECT_WIN_MS);
    bt_enable_reconnect();
}
```

实测时序（v16.5/v16.6）：

```
断开 → +4.0s page-scan window expired -> inquiry
       +10.4s INQUIRY_COMPLETE -> retry 1/2
       +16.8s INQUIRY_COMPLETE -> inquiry stop (2 fails) -> page scan only
```

#### 11.17.6 HID 发送的"未就绪"等待要分两段

`ds5_hid_report_task()` 在 `!custom_hid_get_ready(1)` 时轮询。原用 100 us，实测
`delay_us()` 在短延时上不准确（约 10~25 us 就返回），USB 重枚举期间 `ready` 长时间为 0，
`busy/s` 冲到 **64 万 ~ 101 万/秒**（纯空转占 CPU）。

现在分两段：

```c
if (!custom_hid_get_ready(1)) {
    s_ready_fail++;
    if (++s_ready_streak < 200) delay_us(200);   /* 短暂波动：保持节拍 */
    else                        os_time_dly(1);  /* 枚举中：真睡 10ms */
    continue;
}
s_ready_streak = 0;
```

实测回连第一秒 `busy/s`：**101 万 → 3 千**；稳态约 800（每包约 3 次轮询，亚毫秒）。

#### 11.17.7 本轮验证清单

| 项 | 结果 |
|---|---|
| 断开后自动 inquiry（4s + 6.4s × 2） | ✅ |
| `usb_pause` 等 SOF 停止（~270 ms） | ✅ |
| 延迟撤 USB 只执行一次 | ✅ |
| 重连后不被看门狗误踢 | ✅ |
| 回连瞬间 `busy/s` | ✅ 3 千级（原 101 万） |
| 反复断开/回连 30+ 分钟 | ✅ 无崩溃、无重启 |
