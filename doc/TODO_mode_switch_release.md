# 已解决：模式切换（v22.0 定稿）

> 最后更新：2026-11-30
> 方案：**RTC 域寄存器跨复位传目标模式 + 手柄关机 + 整机重启**；切换过程**完全不写 flash**
> 状态：双向切换稳定（release 实机）；已知残留：**GIP→DS 时手柄要 5s 才关机**（模式切换本身正确）

## 最终实现

```c
/* BT 回调（ds5_hid_input_report）：只置标志，零耗时 */
s_mode_switch_target = mode;
s_mode_switch_req = 1;

/* 独立任务 mode_switch（轮询 10ms） */
1. 写 RTC 域寄存器 R3_RTC_DAT0..3 = {0x5A, 0xA5, mode, chk}
2. 发 HID 特性报告 0x08 / payload[0]=0x02（对齐 BL616 usb_wake.c:55）
   - 最多 3 次，每次等 400ms 看链路是否断
3. gip_stop_timers() / gip_audio_force_close() / usb_pause(1)
4. delay 300ms → cpu_reset()

/* 开机最早期（app_main） */
ds5_mode_boot_apply(): 读 RTC，有效则在此时（USB/BT/音频都没起）写回 NV，然后清 RTC
```

## 关键约束（踩过的坑）

| 事实 | 后果 |
|---|---|
| **GIP 档下写 flash（syscfg_write / NV）会把系统卡死** | 所以切换路径**一行 flash 都不写**，目标模式只存 RTC |
| 写 flash 必须在干净上下文 | 所以 NV 落盘放到开机最早期（`app_main`） |
| 回调里不能做耗时操作 | 组合键只置标志，一切在独立任务里做 |
| `os_taskq_post_type("app_core")` 在 GIP 负载下会失败 | 所以改成**独立任务轮询**，不依赖 taskq |

## 手柄关机：可用手段与残留问题

两种手段都能让手柄快速关机（已实测）：

1. `bt_emitter_cmd_prepare(USER_CTRL_POWER_OFF, 0, NULL)`（关本地蓝牙）
2. HID 特性报告 `0x08` + payload[0]=`0x02`（BL616 `usb_wake.c:55` 同款）

**所以「手柄 5 秒才关机」不是手段不行，而是命令没真正上空**。

已知现象：

- **DS→GIP**：一直能 1s 内关机。原因：DS 档有 0x31/0x39 数据流，L2CAP **credit 持续流动**，报告能发出去。
- **GIP→DS**：报告卡在发送队列，手柄只能等 5s 超时。

已尝试且**无效**的方案（不要重复）：

| 尝试 | 结果 |
|---|---|
| 控制包直发 `l2cap_send` 优先 | 无 credit 时直发也被拒，仍 5s |
| `USER_CTRL_DISCONNECTION_HCI` | 返回 0 但只关本地通道（`wait_lmp_empty: super_timeout`），不上空 |
| `lmp_hci_disconnect(handle, 0x13)` | 未生效（handle 取到但断开没发生） |
| 发报告前先静默 GIP | 反而断了 credit，必定 5s |
| 发报告后再静默（v23.1） | 仍实测 5s |

结论：**GIP 档下这条特性报告的发送时机不可控**，当前接受 5s（模式切换本身正确）。
后续可选方向：换用 interrupt 通道发输出报告（该通道在 GIP 档一定活着），或接受超时。

## 一直有效的经验

- **杰理 USB 设备栈不支持运行中切换 class**：`usb_pause()` 只改 class，不复位端点/DMA；release 版热重枚举必失败。
- **debug 版不能作为判据依据**：串口日志的阻塞延迟会掩盖竞态。
- **NV 读写的存在性不可靠**：读回校验可能命中缓存，复位后才能真正取信。

## 对齐 BL616

| BL616 | 我们 |
|---|---|
| `check_persona_combo()`（主任务） | BT 回调只置标志，独立任务执行 |
| `config_save()`（同步 NVS） | RTC 传递 + 开机早期写 NV（GIP 档不能写 flash） |
| `bt_conn_disconnect()`（HCI Disconnect） | HID 特性报告 0x08（2、手柄关机）；DS→GIP 可靠，GIP→DS 受 credit 影响 |
| 轮询等状态回 IDLE | 轮询 HID 通道关闭 |
| `GLB_SW_System_Reset()` | `cpu_reset()` |
