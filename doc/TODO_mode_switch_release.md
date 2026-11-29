# TODO：正式版（release）模式切换失败

> 记录时间：2026-11-29
> 状态：**未解决，暂停开发**
> 相关提交：`dfc01fd`（v18.2，release 标签 `v18.2-release`）

## 现象

| 版本 | 模式切换 |
|---|---|
| debug（`DS5_RELEASE_BUILD=0`） | ✅ 连续 7 次 DS↔GIP 全部成功，无死机，GIP 有声 |
| **release（`DS5_RELEASE_BUILD=1`）** | ❌ **切换失败**（用户实测） |

同一份代码、同一块板，只差日志开关。

## 当前实现（v18.2）

`ds5_mode_switch_now()` 在 BT 回调里只做「存 NV + 投递任务」，真正的拆建在 `app_core`：

```c
static void ds5_mode_switch_task(void)
{
    ds5_bt_tx_suspend();
    ds5_audio_set_suspended(1);     /* 音频只在切换窗口内挂起 */
    ds5_usb_hid_set_suspended(1);
    gip_stop_timers();
    gip_audio_force_close();

    delay_ms(30);
    usb_pause(1);                   /* 内部等 SOF 静止 20ms（最多 300ms） */
    delay_ms(60);
    usb_start(1, 0);                /* 按 NV 新模式重枚举 */

    gip_audio_stats_reset();
    ds5_audio_set_suspended(0);      /* 立即恢复：GIP 也要出声 */
    if (!ds5_usb_gip_mode) ds5_usb_hid_set_suspended(0);
    ds5_bt_tx_resume();
}
```

## 已知证据

- debug 版日志：`PS+dpad -> mode X` → `usb_pause` → `usb_start` → `controller mode = X (nv)`，全程约 330 ms，BT 链路不断（无 `DISCONNECTION_COMPLETE`）。
- release 版失败时的具体表现**尚未抓到日志**（release 无日志），需要先做一版「release + 仅切换路径打日志」用于定位。

## 主要假设（按可能性排序）

1. **时序竞态**：`usb_pause()` 在 release 下更快返回（没有日志拖慢），60 ms 后 `usb_start()` 时 USB 栈尚未完全拆干净 → 重枚举失败。
   - 验证：把 `delay_ms(60)` 逐步加大到 150 / 300 ms，或改为「等栈内 idle 标志」。
2. **日志本身改变了调度**：`log_info()` 在任务里是阻塞串口输出，debug 版天然把切换过程拉长，掩盖了竞态。
3. **`usb_pause` 的 SOF 静默判据在 release 下失效**：`ds5_usb_sof_count()` 依赖 DS 模式 SOF 中断计数，若切到 GIP 后该计数本就恒为 0，等待逻辑会立即通过。
4. 杰理 USB 栈本身不支持运行中切换 `usb_device_mode()` 的 class（需要先 deinit 再 init，公开 API 未提供）。

## 下一步（恢复开发时按顺序做）

1. 出「release + 切换路径保留日志」的诊断固件，抓失败瞬间的日志（`usb_pause` 前后、`usb_start` 返回、Windows 是否重新枚举）。
2. 若确认是时序：把固定 `delay_ms(60)` 改为**轮询等待**（例如等待 USB 栈 `usb_device_mode()` 后的 `ds5_usb_started`/端点状态），或把等待时间加到 200~300 ms 再测。
3. 查阅杰理 SDK 是否提供 `usb_device_mode` 之外的重枚举 API（如 `usb_device_deinit()`），或参考 SDK 内部 `usb_device_mode()` 在 class 切换时的完整流程。
4. 兜底方案（已验证可行）：**BL616 式重启**——存 NV 后 `cpu_reset()`，开机按新 persona 枚举，手柄 2~4 秒内自动 page 回连（代价：USB 断开重连一次）。见提交 `1ec8729` 之前的 `v18.0` 实现。

## 相关文档

- `doc/audio_pipeline_conclusions.md` §11.17（热切换与稳定性修复记录）
- `doc/pairing_flow.md`（配对/重连流程）
