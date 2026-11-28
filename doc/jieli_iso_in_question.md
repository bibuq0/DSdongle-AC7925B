# AC7925B（AC792N SDK）设备模式 ISO IN 端点除零求助

## 1. 环境

| 项 | 值 |
|---|---|
| 芯片 | Jieli AC7925B（SDK 内部代号 wl83 / AC792N），双核 |
| SDK | AC792N SDK，branch `release/AC792N_SDK_V3`，tag `AC792N_SDK_BETA_V3.1.8_2026-09-24` |
| 板子 | 自研板 V1，8MB flash（GD25Q64）+ 8MB DDR1 |
| 主机 | Windows 11（USB 全速，代码里用 `usb_write_power(usb_id, 0x40)` 强制全速） |
| 应用 | USB 设备模式，自定义协议（Xbox GIP），自建描述符 |

## 2. 已经正常工作（说明设备栈本身没问题）

1. 自定义 HID / vendor 接口枚举、控制传输、中断 IN（0x82）、中断 OUT（0x04）全部正常；
2. **ISO OUT 端点工作正常**：EP3（`0x03`）、`usb_g_ep_config(usb_id, ep|USB_DIR_OUT, USB_ENDPOINT_XFER_ISOC, 1, buf, 228)` + `usb_set_intr_rxe()` + 回调里 `usb_g_iso_read()`，持续收包无异常；
3. UAC2 扬声器（另一 persona）也正常。

## 3. 不工作的部分：新增 ISO IN 端点

目标：在同一配置的 interface 1 alt 1 上新增一个 ISO IN 端点（麦克风上行，非 UAC 类，走我们自己的协议）。

最小复现代码（在 `SET_INTERFACE` 选择 alt 1 时执行）：

```c
usb_enable_ep(usb_id, GIP_ISO_EP_IN);                   /* 0x83，不带 DIR；也试过 0x81 */
usb_g_set_intr_hander(usb_id, GIP_ISO_EP_IN | USB_DIR_IN, gip_audio_iso_in);
usb_g_ep_config(usb_id, GIP_ISO_EP_IN | USB_DIR_IN,
                USB_ENDPOINT_XFER_ISOC, 1, s_iso_in_buf, 64);
gip_audio_fill_in(usb_device);      /* 里面调用 usb_g_iso_write(...) */
```

`gip_audio_fill_in()` 最后一行：

```c
usb_g_iso_write(usb_id, GIP_ISO_EP_IN, buf, 64);   /* 也试过 NULL + usb_alloc_ep_dmabuffer，试过 len=54/64 */
```

**现象**：执行到 `usb_g_iso_write()` 时 CPU1 立刻 `div0_err` 复位。

## 4. 异常现场（每次完全一致）

```
[0-CPU] cpu1 emu err msg : div0_err
exception cpu 1 info :
R0=0 R1=0 R2=0x16a R3=0x40 R4=0x1E8480 R5=0x180937e0
R6=1  R7=0x180b9560 R8=0x180a5954 R9=0x108b48 R11=0x40
RETS=0x180286a6  RETI=0x1802871e   (均在 SDK 库内，非应用代码)
```

- **不需要连任何蓝牙手柄**，只要主机对 interface 1 下发 `SET_INTERFACE(alt=1)`，紧接着第一次 `usb_g_iso_write` 就崩；
- 若把 `usb_g_iso_write` 删掉（只做 `usb_g_ep_config`），则不会崩，但主机收不到数据。

## 5. 已排除的可能（都试过，现象不变）

| 假设 | 做法 | 结果 |
|---|---|---|
| 首包时机/并发 | 延迟 100ms、改到 5ms 定时器任务里发 | 同样 div0 |
| 发送缓冲非法 | 用 `usb_alloc_ep_dmabuffer()`、用 `SEC(.usb_fifo)` 段静态数组、用普通 .bss 数组 | 同样 div0 |
| 端点号不对 | 0x81 → 0x83（`MIC_ISO_EP_IN` 定义值） | 同样 div0 |
| 数据长度问题 | 54 字节 → 补齐到 64（= 端点最大包） | 同样 div0 |
| 调用顺序 | `enable_ep → intr_hander → ep_config → kick`（照 uac2 的 `open_mic`） | 同样 div0 |
| 需要 SOF 驱动 | 改用 `usb_g_set_sof_hander()` | SOF 回调从不触发，无数据 |

## 6. 想请教的问题

1. **AC7925B 设备模式是否支持"非音频类"的 ISO IN 端点？** 还是说 ISO IN 只能由 UAC/UVC 这类内置音频/视频类驱动来使用？
2. `usb_g_iso_write()` 内部似乎用到了某个被 0 除的变量（现场 `R4=0x1E8480 = 2000000`）。**它的前置条件到底是什么？** 例如是否需要：
   - 先调 `uac_mic_stream_open()`（即绑定音频类）？
   - 先 `usb_config()` 里注册该端点类型 / 分配 FIFO？
   - 先 `usb_sof_isr_reg()` 注册 SOF 中断？
   - `usb_g_ep_config()` 的最后一个参数应当是"最大包"还是"每帧字节数"？第 4 个参数（interval）在全速下应填多少？
3. 有没有**"设备模式 + 自定义协议 + ISO IN"的最小例程**（不一定是我们这套描述符），可以对照 `usb_g_ep_config` / `usb_enable_ep` / `usb_g_iso_write` 的正确调用顺序与缓冲要求？
4. 如果确实不支持非音频类 ISO IN，**推荐怎么把麦克风 PCM 上行给主机**？
   - 改用 UAC2/UAC1 的麦克风通道（我们扬声器已在用 UAC2，可复用）；
   - 还是别的 API（例如专用音频发送接口），能给出调用示例最好。

## 7. 相关源码位置

- 我们的实现：`sdk/apps/ds5dongle/common/gip_audio.c`（ISO OUT 正常、ISO IN 崩）
- 我们参考的 SDK 实现：`sdk/apps/common/usb/device/uac2.c` 的 `open_mic()` / `mic_transfer()`
- 端点号定义：`sdk/apps/common/usb/usb_std_class_def.h`（`MIC_ISO_EP_IN 3`、`SPK_ISO_EP_OUT 3`）
- 端点缓冲分配：`sdk/apps/common/usb/usb_config.c` 的 `usb_alloc_ep_dmabuffer()` / `usb_get_ep_buffer()`

## 8. 结论（已解决，2026-11-29）

两个独立问题叠在一起，都已定位：

### 8.1 `usb_g_iso_write()` div0 的根因：端点参数不能带 DIR 位

```c
usb_g_iso_write(usb_id, 0x83, buf, len);      /* ✗ 越界：0x83 被当数组下标 */
usb_g_iso_write(usb_id, 0x83 & 0x0F, buf, len); /* ✓ 与 SDK 的 MIC_ISO_EP_IN(3) 一致 */
```

SDK 里 `uac.c` / `uvc.c` 调用该函数时传的都是**纯端点号**（`MIC_ISO_EP_IN=3`、
`UVC_STREAM_EP_IN=4`），而我们传了带 DIR 位的 `0x83`，库内用它索引外设端点数
组越界读到 0 作为除数 → `div0_err`。

> `usb_g_ep_config()` / `usb_enable_ep()` / `usb_g_set_intr_hander()` 则要求**带 DIR 位**
> （`EP | USB_DIR_IN`），两者约定不同，容易踩坑。

完整的 ISO IN 打开序列（照 `uac1.c` 的 `open_mic()`）：

```c
usb_enable_ep(usb_id, EP);
buf = usb_alloc_ep_dmabuffer(usb_id, EP | USB_DIR_IN, MAXP);
usb_g_set_intr_hander(usb_id, EP | USB_DIR_IN, on_tx_done);
usb_g_ep_config(usb_id, EP | USB_DIR_IN, USB_ENDPOINT_XFER_ISOC, 1, buf, MAXP);
/* 首包 kick：填好 buf 后 */
usb_g_iso_write(usb_id, EP & 0x0F, NULL, MAXP);   /* 传 NULL = 数据已在端点缓冲 */
```

### 8.2 麦克风只推 2 秒就停：`0x39` 音频头的麦克风位

真正的开麦开关在 **0x39 音频控制头**，不是 `0x32`：

```c
pkt[4] = mic_enabled ? 0x7F : 0x7E;   /* BL616 audio.c send_audio_report() 同 */
```

GIP 模式没有 UAC 事件，之前只发了 `0x32` 而没置这个位，于是**只要扬声器出声，
每个 0x39 都在告诉手柄"麦克风关闭"**，手柄推约 2 秒就停。

修法：`gip_audio_set_alt(alt=1)` 里同时 `ds5_report_set_mic_enabled(1)` +
`ds5_bt_mic_status(1)`；`alt=0` 反之。

### 8.3 验证数据（debug 版日志）

```
[DS5_BT]MIC frames=100 len=71          每秒一行，持续
GIP st ... mic=+2010/2s  micunder=+10/2s   （欠载 <1%）
```

Windows 录音：人声清晰、电平持续跳动。
