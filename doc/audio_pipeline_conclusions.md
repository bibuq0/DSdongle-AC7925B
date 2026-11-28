# 音频链路排查结论（2026-11-27 补充）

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
| 实时 | 跟随 | 750–800 |

### 9.4 已知限制：麦克风开关与回报率
- 开麦时回报率略降属正常（USB 带宽/CPU 让给音频）；
- Windows"取消勾选麦克风/停止录音"**不会把 UAC alt setting 切回 0**，SDK 因此不产生
  `USB_AUDIO_MIC_CLOSE`，主机侧带宽不释放，回报率可能停在低位；
- 已对齐 BL616 的做法：`MIC_CLOSE` 到来时卸载 `uac_mic_tx_handler`、停止麦克风上报；
- 真正"关闭流"（退出录音程序 / 切换设备）时该路径生效；若主机始终不关流，属主机行为，设备侧无法感知。
