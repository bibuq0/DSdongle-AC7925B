# 已解决：模式切换（对齐 BL616，v20.1）

> 处理时间：2026-11-29
> 方案：**模式切换 = 让手柄关机（POWER_OFF）+ 等待链路断开 + 整机重启**
> 相关提交：`v19.0`（改成关机+重启）、`v19.1`（POWER_OFF 投递到任务上下文）、`v20.0`（对齐 BL616 流程 + 清理热切换遗留）、`v20.1`（快速断开判据）

## 最终实现（已实机验证）

```c
/* BT 回调（ds5_hid_input_report）：只存 NV + 投递，立即返回 */
ds5_mode_cfg_save(mode);
s_mode_switch_pending = 1;
os_taskq_post_type("app_core", Q_CALLBACK, 2, msg);

/* app_core 任务（对齐 BL616 bt_hid_host_reboot_clean） */
bt_emitter_cmd_prepare(USER_CTRL_POWER_OFF, 0, NULL);   /* ① 断开（手柄随之关机） */
while (ds5_bt_link_up() && 超时 1s) delay_ms(20);      /* ② 轮询等链路断开 */
delay_ms(100);                                          /* ③ */
cpu_reset();                                            /* ④ 冷启动按新 persona 枚举 */
```

`ds5_bt_link_up()` 只看 HID 通道（`hid_control_cid` / `hid_interrupt_cid`）——
层栈的 ACL 标志要晚很多才清，用它判断会每次白等满 1s。

## 实测（v20.1）

```
15.073  PS held: dpad=6
15.078  PS+dpad -> mode DS (reboot)
15.090  mode switch: power off controller (task ctx)
15.114  HID Interrupt closed / HID Control closed
15.150  mode switch: link down after 0ms
15.155  +++++ off 0
15.255  mode switch: reboot into new persona
```

按键→重启 **180 ms**；重启后约 3 s 手柄自动 page 回连（bond 保留）。

## 为什么不能热切换（根因）

杰理 USB 设备栈**不支持运行中切换 class**：
`usb_pause()` 只把 class 设 0，不复位端点/DMA/子模块状态，随后 `usb_start()`
等于在半拆状态重建 → release 版必失败；debug 版靠串口日志拖慢序列偶然能过。
当时还会出现 `axi read reserved memory` 复位（残留 ISO/UAC DMA 写已释放缓存）。

## 放弃的方案（仅作背景）

- v17.1 ~ v17.4：热重枚举（任务上下文 + 完整拆建 + 窗口内挂起音频）
  - debug 可连切多次，**release 必失败**，且曾出现 axi 复位
- 相应代码已在 `v20.0` 删除（`ds5_bt_tx_suspend`、`ds5_audio_set_suspended`、
  `ds5_usb_hid_set_suspended`、`gip_audio_force_close`、`ds5_bt_link_drop`）。

## 对齐 BL616 的对应关系

| BL616 | 我们 |
|---|---|
| `check_persona_combo()`（主任务）存 config 后调 `bt_hid_host_reboot_clean()` | BT 回调里只存 NV + 投递 `app_core` |
| `bt_hid_host_disconnect()` | `USER_CTRL_POWER_OFF`（本栈唯一有效的断开手段） |
| 轮询等状态回 IDLE/SCANNING（最多 2 s） | 轮询 `ds5_bt_link_up()`（最多 1 s） |
| `vTaskDelay(100)` | `delay_ms(100)` |
| `GLB_SW_System_Reset()` | `cpu_reset()` |
