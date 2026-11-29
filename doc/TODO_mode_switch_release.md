# 已解决：模式切换（对齐 BL616，v20.3 定稿）

> 处理时间：2026-11-29
> 方案：**让手柄关机（POWER_OFF）+ 等待链路断开 + 整机重启**，全部动作在 `app_core` 任务里执行
> 验证：**release 版实机正常**（debug 版不再作为判据依据）

## 最终实现（v20.3）

```c
/* BT 回调：只记目标模式 + 投递，不做任何耗时操作 */
s_pending_mode = mode;
s_mode_switch_pending = 1;
os_taskq_post_type("app_core", Q_CALLBACK, 2, msg);

/* app_core 任务 */
ds5_mode_cfg_save_verified(mode);   /* ① 写 NV + 读回校验（最多 3 次） */
delay_ms(300);                       /* ② 等 Flash 落盘 */
bt_emitter_cmd_prepare(USER_CTRL_POWER_OFF, 0, NULL);  /* ③ 手柄关机、链路立断 */
while (ds5_bt_link_up() && 超时 1s) delay_ms(20);      /* ④ 等 HID 通道关闭 */
delay_ms(500);                       /* ⑤ 协议栈断开收尾 */
cpu_reset();                         /* ⑥ 冷启动按新 persona 枚举 */
```

`ds5_bt_link_up()` 只看 HID 通道（`hid_control_cid` / `hid_interrupt_cid`）。

## 实测

```
15.073  PS held: dpad=6
15.078  PS+dpad -> mode DS (reboot)
15.090  mode switch: power off controller (task ctx)
15.114  HID Interrupt closed / HID Control closed
15.150  mode switch: link down after 0ms
15.155  +++++ off 0
15.255  mode switch: reboot into new persona
```

按键→重启 ~180 ms（新增的 300+500 ms 落盘/收尾等待后约 0.8 s）；重启后 ~3 s 手柄自动 page 回连。

## 为什么 release 版一直不行（关键结论）

1. **杰理 USB 设备栈不支持运行中切换 class**：`usb_pause()` 只改 class，不复位端点/DMA；
   `usb_start()` 在半拆状态重建 → release 必失败，还会出 `axi read reserved memory`。
2. **BT 回调里不能做耗时/阻塞操作**：
   - 写 NV（Flash）会打乱协议栈时序 → POWER_OFF 丢失（手柄 5 s 才断）、模式写不进去；
   - 在回调里直接发 POWER_OFF 也会 5 s 才生效；
   - 回调里跑 `opus_decode` 会栈溢出；回调里拆/建 USB 会 `div0_err`。
3. **debug 版靠串口日志的阻塞延迟掩盖了竞态**，所以“debug 好、release 坏”。
   结论：**一律以 release 版表现为判据依据**。

## 对齐 BL616

| BL616 | 我们 |
|---|---|
| `check_persona_combo()`（主任务）存 config 后调 `bt_hid_host_reboot_clean()` | BT 回调只存目标模式 + 投递 `app_core` |
| `config_save()`（带校验） | `ds5_mode_cfg_save_verified()`（写入 + 读回校验） |
| `bt_hid_host_disconnect()` | `USER_CTRL_POWER_OFF`（本栈唯一有效的断开手段，代价是手柄关机） |
| 轮询等状态回 IDLE/SCANNING | 轮询 `ds5_bt_link_up()` |
| `vTaskDelay(100)` | `delay_ms(500)`（给协议栈收尾） |
| `GLB_SW_System_Reset()` | `cpu_reset()` |

## 已废弃的方案（仅作背景）

- v17.1 ~ v17.4：热重枚举（任务上下文 + 完整拆建 + 窗口内挂起音频）——debug 可用、release 必失败。
  对应代码已删：`ds5_bt_tx_suspend`、`ds5_audio_set_suspended`、`ds5_usb_hid_set_suspended`、
  `gip_audio_force_close`、`ds5_bt_link_drop`。
