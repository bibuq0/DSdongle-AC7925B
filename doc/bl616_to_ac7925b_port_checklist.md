# BL616 DS5Dongle → AC7925B 移植清单

> 版本：v0.1（2026-11-24）
> 参考工程：
> - 功能蓝本：`C:\Users\27877\Desktop\bldev\ds5dongle-bl616-master`（BL616 单核，固件 3.22.194H）
> - 双核参考：`C:\Users\27877\Desktop\DS5Dongle`（Pico2W/RP2350，MIT）
> - 目标工程：`D:\DS5Dongle_AC7925B-ds5dongle`（当前只有基础 BT→USB 透传 + 扬声器/触觉）
>
> 本文只是**清单与方案**，不含代码改动。

---

## 0. 一句话结论

BL616 工程的功能 90% 是**纯逻辑**（协议/音频算法/persona 映射），可以照搬；
真正的移植风险集中在三处：**① USB 多 persona 与 GIP 的厂商类/全速约束；② Jieli BT 栈的 L2CAP 流控语义；③ 双核之间的缓存一致性与实时性**。
AC7925B 的双核 DSP + 硬件 SRC + 硬件 FFT 恰好能解决 BL616「GIP 档音频卡顿」的算力根因，但**先把 GIP 的 USB 形态做出来**，否则算力再够也没用。

---

## 1. 两个参考工程的关键结论

### 1.1 Pico2W（双核怎么分）

- **没有 RTOS**：core0 是协作式超级循环（`cyw43_arch_poll` → `tud_task` → `audio_loop` → `interrupt_loop` …），core1 只有一个循环跑 Opus。
- core1 只做两件事：`speaker_proc()`（512 帧重采样 + 编码）、`mic_proc()`（解码）。
- 核间只有 4 条定长队列（`audio_fifo` 2×4KB、`mic_fifo` 8×71B、`mic_decode_fifo` 8、`audio_spk_fifo` 2×200B），**满则丢最旧**。
- 音频能跑起来靠三点：libopus/重采样/协议热路径全部搬进 `.time_critical`（RAM）、队列有界不阻塞、触觉走 3 kHz/64B 独立低速通道内嵌同包。
- 三个可直接照搬的技巧：
  1. **512 帧凑块 + 51200→48000 重采样**（16:15）同时解决帧长对齐和时钟漂移；
  2. **USB mic 按主机 IN FIFO 余量投喂**，欠载注静音；
  3. **凑够帧才发、绝不拆帧**（单包 0x36 / 双包 0x39）。

### 1.2 BL616（要移植的功能全集）

- 41 个源文件、约 18k 行 C；RTOS 任务 10 个，`audio`(prio5) 与 `mic`(prio4) 分居。
- 音频：UAC1 4ch 48k OUT（392B/ms）→ 乒乓 1024 样本（21.33ms=2 帧）→ 触觉 16:1 抽取（ch2/3）→ 512→480 多相 sinc → Opus 10ms/128kbps/CELT **定点** → 0x39 547B（2×64B 触觉 + 2×200B 扬声器 + CRC32）。
- 麦克风：BT 0x31 携带 71B Opus → 4 深队列 → 解码 480 单声道 → 40ms 环 → USB ISO IN 48 对/ms。
- 单核 320MHz 实测：编码 5.6–7ms + 解码 3.3–5ms / 21.33ms 周期 ≈ **88.6%–94%**，`mic` 任务被整段饿死 → 丢帧 → 卡顿。
- **GIP 档音频至今未解决**（AGENTS.md 明确记录），根因是"1 kHz 等时中断 + 优先级饿死"，不是协议错误。
- 5 种 USB persona：DS5、DS5 Edge、DS4、Xbox 360（XUSB）、Xbox One（GIP）。

---

## 2. 平台能力对照

| 维度 | BL616（参考） | AC7925B（目标） | 结论 |
|---|---|---|---|
| CPU | 单核 RISC-V 320MHz | 双核 DSP 192MHz（可 320MHz） | 算力/并行度更好 |
| 内存 | 约 480KB SRAM + 4MB PSRAM | 384KB SRAM + 8MB DDR1 | 缓冲不再是瓶颈，但 DDR 延迟/缓存要处理 |
| 音频加速 | 仅 CPU，Opus 定点 + TCM | **硬件 SRC**、**硬件 FFT**（libopus 已接 pi32v2 后端） | 编码/重采样负载显著下降 |
| BT | blestack（Zephyr 派生，需打 L2CAP send-cb 补丁） | Jieli btstack/btctrler（已能跑 Classic HID Host + 547B 输出） | 需确认流控与 ACL 吞吐 |
| USB | CherryUSB，5 套描述符自由拼装 | Jieli USB 栈，类在编译期固定、描述符运行时拼装 | **最大改造点** |
| Flash/OTA | easyflash + 双槽 FOTA | 8MB flash + SDK update/OTA | 需重做分区与回滚 |
| RTOS | FreeRTOS（7 优先级） | uCOS，任务可绑核（`task_info.core` 1=core0 2=core1） | 现有工程已把音频任务绑到 core1 |

---

## 3. 目标架构（双核分工）

```
                ┌──────────────────────────── AC7925B ────────────────────────────┐
                │                                                                 │
  DualSense ──BT──► core0: btctrler / btstack / L2CAP / HID / persona 协议      │
   (BR/EDR)     │        USB 设备栈（EP0、UAC ISO、HID、GIP 厂商类）              │
                │        config / OTA / LED / 按键 / feature cache                │
                │                          │                                      │
                │                  有界队列（丢最旧）+ spinlock                   │
                │                          ▼                                      │
  PC ─────USB──►│ core1: Opus 编码（扬声器/耳机）、Opus 解码（麦克风）            │
                │        多相/FIR 重采样、触觉抽取、mic 环生产                    │
                │        （稳态不碰 flash、不 printf、不进临界区）                │
                └─────────────────────────────────────────────────────────────────┘
```

### 3.1 核分配原则（照搬 Pico2W 的"协议核 / DSP 核"硬边界）

| core0（协议/IO） | core1（纯 DSP） |
|---|---|
| btctrler、btstack、L2CAP 回调 | Opus 编码器（2ch 扬声器 / 1ch 机身） |
| USB EP0 控制、UAC ISO OUT/IN 回调、HID/GIP 端点 | Opus 解码器（麦克风） |
| DS5 输入解析、SetState 输出转发、persona 切换 | 512→480 重采样、触觉 16:1 抽取 |
| config/remap/OTA/LED/按键/看门狗 | mic PCM 环生产（按 USB 余量切片） |
| BT 发送调度（单写者 + 信用/完成事件） | — |

> 现状：现有 `ds5dongle` 已把 `audio_src`/`audio_opus` 绑到 core1（`app_main.c` 任务表），方向一致，只是 core1 目前只承担了半条链路。

### 3.2 跨核通信与内存

- 队列：用 SDK 的 `cbuffer_t`/`audio_cfifo`（自带硬件 spinlock）或自建定长环 + `spin_lock`；**满则丢最旧**，禁止阻塞等待。
- 缓存：AC7925B 每核有 D-Cache，`asm/dcache.h` 提供 `DcuFlushRegion/DcuInvalidRegion`。共享 PCM 缓冲二选一：
  1. 放 non-cacheable/volatile 段（省 flush，速度略低）；
  2. 队列入队/出队时显式 flush/invalidate（注意代价）。
  **P0 必须先用一个双核 demo 验证这条路径**，否则音频会出随机杂音。
- 代码放置：core1 热路径（Opus、重采样、memcpy）优先放 SRAM 段（`SEC_USED(.xxx)`），DDR 只放缓冲。SDK 是否支持 ITCM 式零等待段需在 P0 确认。

### 3.3 音频流水线（目标参数，沿用 BL616 + 双核）

| 环节 | 参数 | 归属 |
|---|---|---|
| UAC OUT | 4ch/16bit/48k，392B/ms，ISO | core0 |
| 乒乓累积 | 1024 样本/声道（21.33ms = 2 帧） | core0 收，core1 处理 |
| 触觉 | ch2/ch3，48k→3k 16:1 抽取，64B int8/帧 | core1 |
| 重采样 | 512→480（16:15），15 相位 × 8 抽头 q15（或换硬件 SRC） | core1 |
| Opus 编码 | 48k/10ms/CELT/200B 定长槽，128–160kbps，complexity 0→4 可上调 | core1 |
| 0x39 组包 | 547B：2×64B 触觉 + 2×200B 扬声器 + CRC32 | core0 |
| mic 解码 | 71B → 480 单声道，40ms 环，25ms 预缓冲 | core1 |
| USB IN | 2ch/16bit/48k，196B/ms，按 FIFO 余量投喂 | core0 |

---

## 4. 模块移植清单

分类：**A=纯逻辑直接搬**，**B=换 RTOS/中间件适配**，**C=强依赖芯片需重写**。

### 4.1 协议与业务逻辑（A 类，优先做）

| # | BL616 源文件 | 目标文件（建议） | 说明 |
|---|---|---|---|
| 1 | `ds5_protocol.c/h` | `apps/ds5dongle/common/ds5_protocol.c` | CRC32(seed 0xA2/0x53)、0x31 组包；与现有 `crc.c` 合并 |
| 2 | `state_mgr.c` | `common/ds5_state_mgr.c` | SetState 47B 镜像、primer、音量同步 |
| 3 | `xinput.c` | `common/persona_xusb.c` | DS5 63B ↔ XUSB 20B |
| 4 | `ds4.c` | `common/persona_ds4.c` | DS5 ↔ DS4 布局 |
| 5 | `gyro_aim.c` | `common/gyro_aim.c` | 纯计算，libm |
| 6 | `dse.c` | `common/dse.c` | Edge 解锁/预取时序 |
| 7 | `remap.c` | `common/remap.c` | 24 键映射表 |
| 8 | `config.c` 的校验/默认值 | `common/ds5_config.c` | 存储换成 SDK flash/VM |
| 9 | `usb_wake.c` 的 FSM 时序 | `common/usb_wake.c` | 底层换 SDK 远程唤醒 |
| 10 | `led_status.c` | 扩展现有 `board.c` | 单灯/双灯状态机 |
| 11 | `bt_timer.c` | 用 SDK `sys_timer` | 软定时器槽 |

### 4.2 需要适配的中间件层（B 类，工作量最大）

| # | BL616 源文件 | 目标 | 关键差异 |
|---|---|---|---|
| 12 | `bt_hid_host.c`（2184 行） | 扩展 `apps/ds5dongle/bt.c` | blestack → Jieli btstack；**发送完成/流控语义**是核心 |
| 13 | `audio.c`（819 行） | 重写 `common/ds5_audio.c` | FreeRTOS 信号量 → SDK sem/task；libopus 定点 → 现有浮点/硬件 FFT 后端 |
| 14 | `ds5_usb_audio.c`（917 行） | 新 `common/ds5_uac.c` | CherryUSB → Jieli uac1.c/uac_stream.c；4ch OUT/2ch IN 已支持 |
| 15 | `usb_gamepad.c`（3204 行） | 新 `usb_persona.c` + 改 `descriptor.c`/`custom_hid.c` | 描述符运行时切换、5 种 persona、MS OS |
| 16 | `gip.c`（1502 行） | `common/gip.c` | 协议层可搬，`gip_init(send, out)` 已是注入式；USB 形态在此重做 |
| 17 | `main.c` 的任务编排 | `app_main.c` + `common/ds5_task.c` | 任务优先级/绑核重新设计 |
| 18 | `ota_dfu.c`（517 行） | 接 SDK `update.a`/OTA | 双槽 → SDK 的分区与回滚机制 |
| 19 | `perf_stats.c` | 自建轻量计时 | 去掉 mcycle/irq vector 包裹 |

### 4.3 必须重写（C 类）

| # | 位置 | 原因 |
|---|---|---|
| 20 | `usb_gamepad.c` 的 `gip_force_full_speed()` | 直接写 BL616 USB 寄存器；AC7925B 用 **FUSB（usbfd=0）天然全速** 替代 |
| 21 | USB 端点分配/描述符注入 | Jieli 栈运行时拼装描述符，接口顺序/类注册方式不同 |
| 22 | `CMakeLists.txt` 的 TCM 链接脚本替换 | 换成 SDK 的段属性/链接脚本 |
| 23 | `board_config.h` / GPIO / 按键 / LED | 换 `board_ac7925b_dongle.h`（V1 板：键 PC09、灯 PD14、RF 开关 PA14） |
| 24 | easyflash / partition / FOTA | 换 SDK flash/VM/update |
| 25 | `FreeRTOSConfig.h` / `task_prio.h` | 换 uCOS 任务表 |

---

## 5. 分阶段任务清单

### P0 可行性验证（1–2 周，**先做，决定后续路线**）

- [ ] P0-1 双核骨架：core1 建任务跑 Opus 编+解，core0 跑 BT/USB；测跨核队列 + 缓存一致性（杂音/丢帧）
- [ ] P0-2 USB 形态实验：Jieli 栈上做一次 "设备类 FF/47/D0 + MS OS 1.0（`USB_ROOT2` 钩子）+ 自定义 vendor 接口" 枚举，看 Windows 能否出 `XGIP10`
- [ ] P0-3 全速通道：用 `usb_start(0,...)`（FUSB）验证 12Mbps 枚举与 ISO 端点
- [ ] P0-4 BT 吞吐：现有 0x39（547B）在 21.33ms 节拍下连续发 5 分钟，统计丢包/重传/L2CAP 流控事件
- [ ] P0-5 Opus 预算：core1 上 2 路编码 + 1 路解码 + 重采样同时跑，测单周期耗时（目标 < 15ms/21.33ms）
- [ ] P0-6 内存布局：确认 SRAM 段放置、DDR 缓冲、`DcuFlushRegion` 代价
- **验收**：一份 P0 报告 + 三条结论（USB GIP 可行/不可行、双核余量、BT 吞吐上限）

### P1 骨架与基础链路（2–3 周）

- [ ] P1-1 移植 A 类模块（协议/状态/映射/配置/按键）
- [ ] P1-2 重做任务表与双核划分（core0 协议、core1 DSP）
- [ ] P1-3 音频上行完整链路（UAC 4ch → 触觉 → 重采样 → Opus → 0x39），替换现有 `ds5_audio.c`
- [ ] P1-4 音频下行完整链路（0x31 mic → 解码 → 环 → UAC IN），当前是空实现
- [ ] P1-5 BT 侧握手/feature cache/输出转发对齐 BL616
- **验收**：DS5 有线级体验，扬声器+麦克风同时开 30 分钟无卡顿（PC 端录音+放音同时）

### P2 USB persona：DS5 / Edge / DS4（2–3 周）

- [ ] P2-1 描述符运行时切换（VID/PID/字符串/report descriptor）
- [ ] P2-2 Edge 自动识别与 PID 切换
- [ ] P2-3 DS4 映射
- [ ] P2-4 配置桥（0xF6–0xF9/0xFB）：WinUSB 或 HID 隧道
- **验收**：Steam/SDL 识别三种身份，配置工具可读写

### P3 Xbox 360（XUSB）（1–2 周）

- [ ] P3-1 XUSB 描述符与 20B 输入映射
- [ ] P3-2 震动/扳机映射
- **验收**：Windows 游戏按 XInput 识别

### P4 Xbox One / GIP（4–8 周，**最大不确定性**）

- [ ] P4-1 GIP 协议层（ANNOUNCE/IDENTIFY 分片/keepalive/0x09 震动/0x07 Guide/0x0B 配置隧道）
- [ ] P4-2 单功能厂商设备形态（FF/47/D0、MS OS 1.0、全速、无复合）
- [ ] P4-3 GIP 厂商 ISO 音频（OUT 198B=6B头+192B PCM；IN 54B=6B头+48B 24k mono）
- [ ] P4-4 全速下的音频节拍与双核负载验证（**这是 BL616 没解决的那道题**）
- **验收**：Windows `xboxgip` 识别为 Xbox 手柄，耳机扬声器+麦克风同时开不卡

### P5 周边功能（3–4 周，可并行）

- [ ] P5-1 OTA（SDK update + 双槽/回滚）
- [ ] P5-2 多手柄记忆（8 个）+ 组合键切档
- [ ] P5-3 陀螺仪瞄准 / 按键映射 / 玩家灯电量表
- [ ] P5-4 USB 远程唤醒
- [ ] P5-5 companion 应用协议兼容（或改协议）
- [ ] P5-6 功耗/挂起/恢复

---

## 6. 风险登记册

| ID | 风险 | 影响 | 缓解 |
|---|---|---|---|
| R1 | Jieli USB 栈类在编译期固定，5 种 persona 需运行时换描述符 | 高 | P0-2 先做最小实验；必要时为 GIP 写独立轻量 USB 设备层 |
| R2 | GIP 要求**单功能厂商设备**（不能复合）、**全速**、MS OS 1.0 | 高 | 运行时 `usb_write_power(0x40)` 降速（P0-3 验证），FUSB 作备选；设备类按 persona 覆盖（D7：不再受 macOS 的 0xEF 约束） |
| R3 | GIP 厂商 ISO 音频接口无现成类 | 高 | 复用 uac1.c 的 ISO 端点代码，改描述符与回调，不新写控制器驱动 |
| R4 | Jieli L2CAP 无"发送完成"回调，只有信用/队列语义 | 中 | 用现有 `L2CAP_EVENT_CREDITS` + 单包在飞 + 超时看门狗；P0-4 实测 |
| R5 | 双核 D-Cache 不一致导致音频杂音 | 中 | non-cacheable 段或显式 flush；P0-1 验证 |
| R6 | Opus 双向并发在 192MHz 下余量不足 | 中 | 硬件 FFT + 硬件 SRC + 可升 320MHz；P0-5 实测后再定 complexity |
| R7 | 8MB flash 分区与 SDK OTA 机制冲突 | 中 | 沿用 SDK 分区方案，先做 P5-1 再谈双槽 |
| R8 | **许可证**：BL616 工程是 GPL-3.0 | 高（法律） | 商业分发需开源；或只借鉴协议/时序，代码 clean-room 重写 |
| R9 | Windows devnode/MS OS 缓存 | 低 | 每次改描述符 bump `bcdDevice` + 序列号 |
| R10 | 挂起/恢复后 ISO 端点死 | 低 | 照搬 BL616 的 suspend/resume 重挂逻辑 |
| R11 | ~~HUSB 无法用软件强制全速~~ **已解除** | 低 | 实测 `usb_write_power(0x40)` 即停在全速（bSpeed=2），全速下接口枚举正常；GIP 档直接复用 |
| R12 | GIP 要求单功能设备，但 AC7925B 的 USB 栈按复合设备组织（UAC+HID） | 高 | GIP persona 单独一套描述符与接口注册，不与 UAC 共存 |

---

## 7. 粗略工作量

| 阶段 | 人周（1 人） | 说明 |
|---|---|---|
| P0 | 1–2 | 决定路线 |
| P1 | 2–3 | 音频全链路是重点 |
| P2 | 2–3 | 描述符切换复用 |
| P3 | 1–2 | 简单 |
| P4 | 4–8 | 取决于 P0-2 结论 |
| P5 | 3–4 | 可并行 |
| **合计** | **13–22 人周** | 不含调试/认证/量产 |

---

## 8. 已确认决策（2026-11-24）

| # | 决策 | 影响 |
|---|---|---|
| D1 | **GIP 必须做**，不是可选项 | P4 从"视 P0 结论"变为必做；P0-2/P0-3 的结论只影响实现路径，不影响是否做 |
| D2 | **AC7925B 侧代码也会开源** | GPL-3.0 兼容，BL616 代码可直接移植，保留版权头与来源说明即可 |
| D3 | **companion 应用要同时兼容 BL616 和 AC7925B** | 必须保持 `0xF6–0xF9 / 0xFB` 报文与 GIP 的 `045E:0B84` HID 隧道；`config_body` 41 字节布局**只能尾部追加**；需要平台可识别字段（建议在 `0xF8` 版本串带平台标识，或尾部追加 capability 字节） |
| D4 | **在现有 `apps/ds5dongle` 上增量开发** | 不新建 app；通过编译宏/分支保留旧路径，便于回退 |
| D5 | **core1 专职 `speaker_proc()` + `mic_proc()`** | 照搬 Pico2W 的核边界：core1 只做重采样 + Opus 编解码，core0 负责 BT/USB/协议 |
| D6 | **只做高速固件**（单份固件，HS 为主）；**仅 GIP persona 运行时降到全速** | 不做 FS 专用固件；persona 切换时重新初始化 USB 并切速度 |
| D7 | **只支持 Windows + Linux**，不要求 macOS | `user_setup.c` 里为 macOS 强写设备类 `0xEF` 的妥协可以按 persona 覆盖/去掉 |

---

## 9. P0 详细任务（可执行）

> P0 的目标不是"做出功能"，而是用最小实验回答三个问题：
> ① core1 的实时预算够不够；② Jieli USB 栈能不能做出 GIP 形态；③ BT 链路能不能稳定扛住 547B/21.33ms + 71B/10ms 双向。
> 每项都要有可复现的测量方法和归档数据。

### P0-1 双核音频骨架（最高优先级）

**目标**：在 AC7925B 上复刻 Pico 的 core1 结构，先不接 BT/USB，用合成数据跑通。

任务：
- [ ] 任务表新增 `{"ds5_dsp", 12, 2048, 128, NULL, 2}`（`core=2` → 绑 core1）；现有 `audio_src`/`audio_opus` 保留但先不启用，避免抢核。
- [ ] `ds5_dsp` 主循环：`有 speaker 块 → speaker_proc()`；`有 mic 帧 → mic_proc()`；都没有则 `os_sem_pend(&dsp_sem, 5)` 让出。
- [ ] `speaker_proc()`：512 帧 4ch PCM → 拆 ch0/1（扬声器）与 ch2/3（触觉）→ 51.2k→48k 重采样（先沿用现有硬件 SRC，再对比软件多相）→ Opus 编码 200B → 结果入队。
- [ ] `mic_proc()`：71B Opus → 解码 480 单声道 → 结果入队。
- [ ] 跨核队列：自建 SPSC 定长环 + `spin_lock_irq`，元素定长；**满则丢最旧并计数**。
- [ ] 缓存策略二选一并对比：A) 缓冲放 `SEC_USED(.volatile_ram)` 之类无 cache 段；B) 出入队显式 `DcuFlushRegion/DcuInvalidRegion`。
- [ ] 压测：core0 用定时器按 1ms 喂 384B 合成 PCM，统计每周期 core1 耗时、队列深度、丢帧数，连续跑 1 小时。

**验收**：单周期（2 帧编码 + 1 帧解码）< 15ms（周期 21.33ms）、抖动 < 2ms、1 小时 0 丢帧、core1 稳态无 flash 访问。

### P0-2 GIP USB 形态最小验证（决定 P4 路径）

- [ ] 设备描述符运行时覆盖：`descriptor.c` 增加 persona 分支，GIP 档输出 `bcdUSB 0x0200`、设备类 **FF/47/D0**、无 BOS（注意 `user_setup.c` 现在会强写 `0xEF`，要按 persona 跳过）。
- [ ] 字符串 0xEE（`MSFT100`，vendor code 0x20）：`get_string_ee()` 目前**只有定义没有调用**，需在 `user_setup.c` 的 `USB_DT_STRING` 分支里接上索引 0xEE。
- [ ] 注册一个最小 vendor 接口（复制 `custom_hid.c` 精简）：IN `0x81` / OUT `0x04`，64B，interrupt。
- [ ] Windows 侧验证：是否收到 `GET_DESCRIPTOR(0xEE)`、是否发出 vendor code 0x20 请求、`MS_COMP_XGIP10` 是否生效（设备管理器 / `pnputil /enum-devices` 看是否绑定 `xboxgip.sys`）。
- [ ] 记录失败模式与备选路径（例如改 PID/序列号硬绑、或用 MS OS 2.0 + 复合——注意 BL616 实测复合会蓝屏）。

**验收**：Windows 出现 Xbox 控制器设备并加载 xboxgip；USB 描述符 dump 存档。

### P0-3 在 HUSB 上运行时降全速（GIP 专用，**当前最关键路径**）

**硬件约束（已确认）**：板子只把 `HUSBDM/HUSBDP` 引到 USB 座，**FUSB 没有引出**。
所以"换 FUSB 做全速口"不可行，GIP 只能在 HUSB 上运行时降速——**这条实验决定 GIP 能不能做**。

**已查明的机制**：SDK 里 HS/FS 的差异集中在 `usb_write_power()` 的两个常量——
`usb_device.c` 的 `usb_device_init()` / `usb_device_deinit()` 中：

```c
#if defined(FUSB_MODE) && FUSB_MODE
    usb_write_power(usb_id, 0x40);   // USB1.1（全速）构建
#elif defined(FUSB_MODE) && (FUSB_MODE==0)
    usb_write_power(usb_id, 0x60);   // USB2.0（高速）构建
#endif
```

推断 `0x60` 比 `0x40` 多出的 **bit5 是 HS 使能/高速 chirp 开关**，清掉它应停留在全速。
但 `usb_write_power` 是杰理私有位定义（`usb_config.c` 用 `BIT(2)` 表示 resume，不是标准 MUSB），
**必须实测**。

任务：
- [ ] 在 GIP persona 初始化时写 `usb_write_power(id, 0x40)`，软断开 → 重连重新枚举。
- [ ] 设备侧打印 `usb_device->bSpeed`（1=FULL/2=HIGH）确认实际速度；主机侧用 USBView / `dmesg` 交叉验证。
- [ ] 若仍为 HIGH：试 `usb_write_devctl(id, usb_read_devctl(id) | BIT(1))`（标准 MUSB 的 FSDev 位，需先确认该位在本芯片的含义），以及二者组合。
- [ ] 若软件仍压不住：记录结论并进入决策点（见 R11）。
- [ ] 全速确认后，验证 ISO 节奏（`bInterval=1`、OUT 228B / IN 64B）与 persona 往返切换 ≥20 次。

> 探针已实现（2026-11-24，临时代码，验证后删除）：
> `usb_device.c` 增加 `usb_ds5_power_init`（0 → 默认 0x60，保持原行为）；
> `apps/ds5dongle/usb.c` 增加 `ds5_usb_fs_probe(mode)` / `ds5_usb_fs_report()`；
> `uart_cmd.c` 增加串口命令：`F`=0x40、`G`=0x60、`J`=0x40+DEVCTL.bit1、`K`=0x60+DEVCTL.bit1、`P`=查询。
> 每秒打印 `[FS_PROBE] mode=.. bSpeed=.. POWER=.. DEVCTL=..`。

**验收 / Go-NoGo**：**已判定为 Go（2026-11-25 实测通过）**

实测结果（USB 报告 0x02 + `AA 55 <cmd>` 通道下发命令，读设备自报 `bSpeed`）：

| 命令 | POWER | DEVCTL.bit1 | bSpeed | 结论 |
|---|---|---|---|---|
| G | 0x60 | 0 | 3 | HIGH |
| F | 0x40 | 0 | 2 | **FULL** |
| J | 0x40 | 1 | 2 | **FULL** |
| K | 0x60 | 1 | 3 | HIGH |

- **`usb_write_power()` 的 bit5（0x60 相对 0x40）就是高速使能位**，清掉即停在全速；
  `DEVCTL.bit1` 对本芯片没有作用（写入不粘、读回恒 0），不要再折腾。
- **POWER 的 bit4 是硬件回读的"已进入高速"状态位**：写 0x60 后读回 0x70、写 0x40 后读回 0x40，
  因此运行时判断当前速度用 `usb_read_power() & BIT(4)` 即可，不必依赖 `bSpeed`。
- 全速下复合设备（`MI_00` 音频、`MI_03` HID、Game Controller）**全部正常枚举**，
  说明 GIP persona 可以用同一套 USB 栈、只需在初始化时改写 POWER 值。
- 结论：**不需要改板引出 FUSB，也不需要单独的全速固件**；GIP 档切换时
  `usb_pause()` → `usb_write_power(0x40)` → `usb_start()` 即可。

> 测量方法沉淀：设备侧 `bSpeed` 映射为 `USB_SPEED_*`（2=FULL、3=HIGH），
> 通过产品名字符串上报，主机用 `DEVPKEY_Device_BusReportedDeviceDesc` 读取，
> 全程不依赖串口。

> 另发现两个与调试相关的坑（已记录，后续清理探针时一并处理）：
> 1. release 模式（未定义 `CONFIG_DEBUG_ENABLE`）下 `debug.c` 会把
>    `log_print/printf/puts/putchar` 全部编译成空实现，所有 `log_info` 静默丢失；
>    调试期必须打开 `CONFIG_DEBUG_ENABLE`。
> 2. `dev_open("uart0") + IOCTL_UART_START` 会接管 dlog 的 UART0 输出，
>    一旦成功执行，串口日志全部消失；串口命令通道不能这么用。

> 不要用改 `FUSB_MODE=1` 重编来"验证"：那会把整个固件变成 USB1.1，与"只做高速固件"的要求冲突，
> 只能作为诊断手段，不能作为交付形态。

### P0-4 BT 双向吞吐

- [ ] 现有 0x39（547B）按 21.33ms 节拍连续发 5 分钟。
- [ ] 同时叠加 0x31 麦克风回传（71B/10ms）与 0x31 输入透传。
- [ ] 记录 L2CAP credit 事件、发送失败、重传、断链；对比 MTU/ACL 缓冲参数。

**验收**：5 分钟 0 断链、丢包 < 0.1%、端到端时延 < 30ms。

### P0-5 Opus 预算曲线

- [ ] core1 同时跑 2ch 编码 + 1ch 解码 + 重采样，complexity 分别取 0 / 4 / 10。
- [ ] 分别测 192MHz 与 320MHz，给出推荐工作点与余量。

**验收**：一张耗时/余量表，明确"默认配置"。

### P0-6 内存与段布局

- [ ] 统计 SRAM 剩余、Opus 状态与缓冲放 DDR 的延迟影响、能否把 Opus 放 SRAM 段。
- [ ] 确认 `SEC_USED` 可用段清单（`.volatile_ram` / `.sram` 等）与链接脚本约束。

**验收**：内存预算表 + 段放置方案。

---

## 9. P0-2 GIP 枚举结果（2026-11-25 实测通过）

Windows 已把 AC7925B 识别为 Xbox 控制器：

```
USB\VID_045E&PID_0B12\GIP6CCB15B8D4A2C
Status: OK   Class: XboxComposite   FriendlyName: Xbox 控制器
Driver: dc1-controller.inf   ProblemCode: 0
xboxgip 服务: Running
```

实现要点（全部已验证）：

| 项 | 做法 |
|---|---|
| 设备级 class | `FF/47/D0`，替换 `user_setup.c` 里为 macOS 强写的 `0xEF` |
| 接口 | 复用 custom_hid 的端点框架，改成厂商类接口（1 接口 + IN/OUT 两个中断端点 64B） |
| MS OS 1.0 | 字符串 `0xEE` 返回 `MSFT100`+vendor code `0x90`；vendor 请求 `0x90` 返回 40 字节 Extended Compat ID，`XGIP10` |
| 全速 | `usb_write_power(0x40)`（见 P0-3） |
| **缓存规避** | **必须换 VID/PID/bcdDevice**：`054C:0CE6` 因 Windows `usbflags` 缓存会跳过 MS OS 查询；换成 `045E:0B12` / `0x0526` 后立即成功。序列号同时加 `GIP` 前缀 |

**结论**：GIP 的 USB 形态在 AC7925B 上完全可行，不需要改板、不需要第二份固件。
下一步进入 GIP 协议层（ANNOUNCE → IDENTIFY → 输入/震动），再做厂商 ISO 音频。

### GIP 协议层打通（2026-11-25 实测）

移植 `gip.c/gip.h` 后，按以下接线跑通：

| 接线点 | 做法 |
|---|---|
| 发送 | `gip_init()` 注入发送函数 → `custom_hid_tx_data(1, pkt, len)` |
| 接收 | `custom_hid_rx_handler` 的 GIP 分支 → `gip_on_out(buf, len)`（中断只拷贝） |
| 周期 | 5ms `sys_timer` → `gip_tick(now)` + 125Hz 输入发送 |
| 输入 | DS5 BT 报文 `packet+3` → `gip_set_input()` |
| 输出 | `gip_out_cb`（震动 10 字节 xin）|
| **关键坑** | 厂商类接口收不到 HID `SET_IDLE`，`custom_hid_get_ready()` 永远 false。新增 `custom_hid_force_ready()` 手动置 `cfg_done` |
| **关键坑** | 输入报文必须由调用方用 `gip_get_input_packet()` 取包后自行发送，协议层只编码 |

实测结果（`XInputGetState`，20 秒采样）：`dwPacketNumber` 229 → 1815（约 80–100 帧/秒），
摇杆、面键、肩键、双摇杆按下、扳机全部正确上报。Windows 侧子设备：
`XboxComposite / XINPUT 兼容的 HID 设备 / Xbox Controller`。

**震动与音频**：均已打通，见第 11 节。

### 走过的弯路：UAC1 方案（已废弃，勿采用）

中途曾对照 BL616 的 `config_desc_gip`（那是 **DualSense/XUSB 复合 persona** 的音频块）
把 GIP 音频做成标准 UAC1（`SPEAKER_CLASS|MIC_CLASS`）。实测 Windows 能枚举出
`耳机 (Xbox Controller)` 并在主机侧渲染（WASAPI 峰值 0.3662），麦克风流也能打开
（`USB_AUDIO_MIC_OPEN`），但扬声器流的 `SET_INTERFACE(alt1)` 始终不来，
`open_spk` 不触发、PCM 进不了管线。

原因：minimal GIP 用的不是 UAC，而是**接口 1 的厂商 ISO**（见第 11 节）。
该方案已全部回退，板级类配置恢复为 `AUDIO_CLASS|CUSTOM_HID_CLASS`（DS5 的 UAC2 4ch 不受影响）。

---

## 10. P0 交付物

1. `docs/p0_dualcore_audio.md`：耗时表、队列深度、丢帧统计、缓存方案结论。
2. `docs/p0_usb_gip_probe.md`：描述符 dump、Windows 枚举结果、驱动绑定截图/日志、结论（可行/不可行/备选路径）。
3. `docs/p0_bt_throughput.md`：5 分钟统计与参数表。
4. 一个可回退的 demo 分支（不污染 `apps/ds5dongle` 主路径，用编译宏 `DS5_P0_DEMO` 隔离）。

## 11. 决策后的路线调整

- P4（GIP）确定要做，因此 **P0-2 的结论要尽早拿到**：若 MS OS 1.0 + 厂商类在 Jieli 栈上走不通，需要在 P1 阶段就并行准备"为 GIP 单独写轻量 USB 设备层"的方案，而不是等到 P4。
- D3 要求双平台兼容，意味着 **配置协议与 `config_body` 布局从第一行代码起就按 BL616 的 41 字节格式实现**，不要先做一版再改。
- D5 要求 core1 只跑 `speaker_proc`/`mic_proc`，因此 core0 的 UAC 回调、组包、BT 发送都必须是非阻塞的（回调里只做拷贝入队）。

---

## 11. GIP 全链路打通（2026-11-25 里程碑）

在 AC7925B 上，GIP（Xbox One/Series）persona 已经完整可用：

| 能力 | 状态 | 关键实现 |
|---|---|---|
| USB 枚举 / MS OS 1.0 / XGIP10 | ✅ | `FF/47/D0` + 0xEE 字符串 + vendor 0x90 + `045E:0B12`/`bcdDevice 0x0526` 规避缓存 |
| 全速 | ✅ | `usb_write_power(0x40)` |
| `xboxgip` 驱动 / XInput | ✅ | Windows 识别为 Xbox 控制器，XInput 摇杆/按键/扳机实测 |
| 输入上报 | ✅ | `gip.c` 协议层，DS5 BT 报文 → `gip_set_input()`，125Hz 发送 |
| 震动 | ✅ | GIP 0x09 → `xin[3]/[4]` → DS5 ERM 马达 |
| **音频** | ✅ | **GIP 厂商 ISO（接口 1 alt1）→ 4ch 扩展 → Opus → BT 0x39，手柄扬声器实测出声** |

音频数据实测：`audio` 计数 385,920 B/s = 48kHz×4ch×2B×1ms；`[DS5_AUDIO]speaker src out` 持续输出。

移植依据：BL616 `src/usb_gamepad.c` 的 `config_desc_gip_min`（接口 0 = GIP 中断，
接口 1 alt0 空 / alt1 = ISO OUT MPS228 + IN MPS64，OUT 包 198B / IN 包 54B）。

**剩余工作**：麦克风回传（GIP IN 54B 目前发静音）、清理全部临时探针代码、
persona 运行时切换、关闭 `CONFIG_DEBUG_ENABLE` 出 release 固件。

---

## 12. 麦克风回传：当前状态与明日待办（2026-11-25 收工）

### 已打通
- GIP 音频 alt1 打开后，`ds5_bt_mic_status(1)`（DS5 0x32 扩展输出，pkt[4]=0x03/0x02）每秒重发 → **手柄确实开始推流**：串口持续 `MIC frame len=75`
- 输入报告解析修正：BT 层给的是带 `0xA1` 头的完整报文（`packet[1]`=报告 ID、`packet[2]`=flags、麦克风数据 `packet+4`）；`0x01` 简易报告不再被当成 63 字节状态解析（**GameBar 乱弹已消失**）
- 栈溢出已解决：解码移到专用 `gip_mic` 任务（BT 回调和 5ms 定时器任务的栈都不够跑 `opus_decode`）

### 遗留问题（明天从这里继续）
1. **录音机无波形**。先确认解码到底有没有跑：
   - `gip_audio.c` 里剩余的 `log_info` 打不出来（只有 `printf` 有效）→ 把 `gip_mic_decode()` 的关键日志改成 `printf`
   - 加每 2 秒统计：进入队列帧数 / 解码成功帧数 / 写入 ring 的采样数
2. **麦克风帧速率只有 1–2 帧/秒**（正常应 100 帧/秒）。怀疑 BT L2CAP 报道被丢（日志里出现过 `btprofile: qfull`），或每帧 `log_info` 本身拖慢回调 → 先去掉每帧日志再测速率。
3. 若解码正常但 Windows 收不到：检查 GIP IN 54B 包是否真的在发（`gip_audio_alt1_active()` + `s_in_pkts` 统计）。

### 提交记录
`5f6b832` 报告解析修正 → `d763a1d` 解码移出回调 → `279f614` 专用解码任务。

---

## 13. 扬声器链路排查记录（2026-11-26，DS 形态）

按时间顺序记录的**实测结论**，后续改动前请先读这一节，避免重复踩坑。

### 13.1 已定位并修复的问题

| # | 现象 | 根因 | 修复 |
|---|---|---|---|
| 1 | 手柄一连上就重启（div0） | `usb_start()` 防重入判断只对 GIP 生效，DS 形态手柄连接时会二次初始化 USB 栈 | `aa4f91f`：改为所有形态生效 |
| 2 | 麦克风"只有第一声" | `gip_mic_decode()` 挂在 `ds5_audio_opus_task` 里，该任务在无扬声器数据时永久阻塞 | `3b7d6e0`：拆出独立 `mic_proc`（核 1），并把扬声器任务恢复永久等待 |
| 3 | 麦克风沙沙噪声 | Opus 帧被整段（75 B）喂给解码器，真实帧只有 71 B | `e0f2cfb`：只喂 71 B（对齐 BL616 的 `MIC_OPUS_SIZE`） |
| 4 | 声音"一顿一顿" | 尾巴静音帧用"队列空"判断停流，而队列是脉冲式，每 10 ms 都误判 → 每帧夹 3 个静音帧 | `0626429`：改为 `USB_AUDIO_PLAY_CLOSE` 事件触发 |
| 5 | 每秒只有 93% 的音频（欠速） | 扬声器 SRC 被配成 51200→48000，而主机实际就是 48000 | 先旁路（`e356700`），后按 BL616 改成 512→480 sinc（`fd395cb`） |
| 6 | 声音不纯净/发毛 | **0x39 包结构错**：触觉/扬声器顺序反了、且**末尾 4 字节 CRC32 没写（全 0）** | `4d3835b`：按 BL616 重写，补 CRC32（seed 0xA2）+ 顺序对齐 + `buf_len 56` |

### 13.2 关键实测数据

| 配置 | `enc avg`（10 ms 帧） | 备注 |
|---|---|---|
| 192 MHz，SFC 48 MHz，complexity 0 | 3.4–4.8 ms | 基线 |
| 192 MHz，SFC **96 MHz** | 3.4–4.8 ms | **无变化 → 取指不是瓶颈** |
| 240 MHz | ~2.8–3.2 ms | |
| **320 MHz，complexity 5，LTO 库** | **2.5–4.3 ms** | 当前基线 |
| 320 MHz，complexity 5，**非 LTO 库** | 4–5 ms | `backends 0x10f → 0x100`，汇编内核丢失 |

### 13.3 已排除的假设（不必再试）

- **把 Opus 搬进片内 SRAM**：
  - LTO 版 `libopus.a` 链接后只有单一 `.text`，链接脚本无法按函数/成员放置（已用 `llvm-objdump -h sdk.elf` 验证）；
  - 非 LTO 重建可拿到 `.text.<函数名>` 分段并成功搬入 ram0（`.ram0_data` 10 KB → 74 KB），但**该库丢失 pi32v2 汇编内核**，编码反而更慢；
  - 该组合烧录后板子无法启动（原因未确认，uboot 模式可救），已回退。
- **提高 flash 取指速度**（SFC 48→96 MHz）：`enc avg` 无变化。
- **complexity 0 → 5 消除嘶声**：单独无效，真正原因是 0x39 缺 CRC。
- **BSS/堆放在 DDR**：代码本来就在 DDR（`.text` 起始 = `SDRAM_ORIGIN = 0x18000120`），DDR 里跑代码是默认行为，不是问题。

### 13.4 与 BL616 的差异（有意保留）

| 项 | BL616 | 本工程 | 原因 |
|---|---|---|---|
| 码率 | 128 kbps | 160 kbps | 用户要求更高码率 |
| 带宽 | SUPERWIDEBAND | FULLBAND | 用户要求全带宽 |
| complexity | 0 | 5 | 320 MHz 有余量，音质更好 |
| 累加块 | 1024 帧/周期 | 512 帧/周期 | 待评估，当前听感正常 |

### 13.5 已知偏差（暂不处理）

`elem ≈ 93/s`：512→480 重采样的固有结果（音频速率 = 实时 93.75%）。**BL616 同样如此**（其代码中无任何速率补偿逻辑），实测长播 90 秒无异常，故不额外补偿。

### 13.6 当前音频链基线

```
UAC 48k 4ch → ch1/2 累加 512 帧 → 多相 sinc 512→480 → Opus(160k VBR 全带宽 complexity5)
            → 0x39 (头 0x91 + 触觉 0xD2×2 + 扬声器 0xD3×2 + CRC32) → BT
            ch3/4 → 硬件 SRC 48k→3k → 触觉
麦克风：BT 71B Opus 帧 → mic_proc(核1) 解码 → UAC1 48k 2ch 上行
```

对应提交：`4d3835b`（0x39 CRC）、`3e9ab9f`（complexity 5）、`dfa85a0`（320 MHz 基线）。
