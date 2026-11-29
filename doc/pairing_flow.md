# 配对与重连流程（当前实现，`v16.x`）

> 代码位置：`sdk/apps/ds5dongle/bt.c`（扫描/配对状态机）、`app_main.c`（电源键）、
> `common/ds5_bt.c`（模式切换）。

## 0. 一句话概括

- **有配对记录**：开机只开 page scan，手柄自己连回来（快），4 秒没连上才去 inquiry；
- **无配对记录**：直接 inquiry，扫到 "DualSense Wireless Controller" 就主动发起连接；
- **陌生设备**：靠 SS**只接受 outgoing（我们自己发起的）连接** + 持久化黑名单双重拦截。

## 1. 状态与判定

| 变量 | 含义 |
|---|---|
| `s_have_bond` | NV 标记：曾经配对成功过（`CFG_USER_DEFINE_BEGIN+5`） |
| `new_pair` | 本次连接是**我们主动发起**的配对（inquiry 命中后置 1） |
| `bt_acl_connected` | ACL 已建立 |
| `s_reconn_win` | 已配对回连窗口（page scan 专用，`DS5_RECONNECT_WIN_MS`=4000） |
| `s_scan_fail` | inquiry 尝试次数，达 `DS5_MAX_SCAN_RETRIES`=2 后不再自动扫 |
| `s_bl[]` | 黑名单（最多 8 个 MAC，NV 持久化） |

### SSP（配对确认）策略

```c
u8 accept = new_pair ? 1 : 0;   /* 只接受我们自己发起的那次配对 */
```

已配对的手柄回连用 link key，**不会触发 SSP**，所以不会误拒。
陌生设备主动连上来 → `accept=0` → 拒绝，同时记黑名单。

## 2. 开机流程（有/无配对）

```mermaid
flowchart TD
    A[BT_STATUS_INIT_OK] --> B[读 NV：paired-flag / 黑名单]
    B --> C{paired-flag == 1 ?}
    C -- 有配对 --> D[只开 page scan<br/>4s 回连窗口启动]
    C -- 无配对 --> E[直接 inquiry]
    D --> F{窗口内手柄连上？}
    F -- 是 --> G[BT_STATUS_FIRST_CONNECTED]
    F -- 否 4s 到期 --> H[inquiry<br/>s_scan_fail++]
    H --> I{扫到 DualSense？}
    I -- 是 --> J[new_pair=1<br/>向该 MAC 发起 Page]
    I -- 否（失败2次）--> K[停止自动扫描<br/>只留 page scan]
    J --> L[ACL + 鉴权/配对]
    E --> I
```

## 3. 新配对（首次或清配对之后）

```mermaid
sequenceDiagram
    participant U as 手柄
    participant D as Dongle
    participant N as NV

    Note over D: 无 paired-flag，直接 inquiry
    D->>U: Inquiry（DS5_INQUIRY_LENGTH=5 ≈ 6.4s）
    U-->>D: Inquiry Result "DualSense Wireless Controller"
    Note over D: bt_ds5_inquiry_result()<br/>new_pair=1, 记下 MAC<br/>返回 TRUE → 库停止 inquiry 并 Page
    D->>U: Page（发起连接）
    U-->>D: ACL 建立（BT_STATUS_FIRST_CONNECTED）
    D->>D: 停 inquiry、保存 peer MAC
    U-->>D: SSP User Confirmation
    Note over D: accept = new_pair ? 1 : 0 → 1
    D->>U: 接受配对 + 存 link key（VM）
    D->>N: paired-flag = 1
    D->>U: HID Control L2CAP 主动打开（bt_l2cap_open_control）
    U-->>D: HID Control / HID Interrupt 通道打开
    Note over D: new_pair 清 0，ds5_bond_flag_confirm()
    D->>U: 0x31/0x39 流开始（输入/音频）
```

要点：

1. **必须是 dongle 主动发起**（inquiry → Page），否则 SSP 被拒；
2. 配对成功后 **立刻写 `paired-flag=1`**，下次开机走"有配对"分支；
3. HID 通道由 dongle 主动 open（`new_pair` 分支），回连时则等手柄来开。

## 4. 已配对重连（开机 / 手柄重新开机 / dongle 复位后）

```mermaid
sequenceDiagram
    participant U as 手柄
    participant D as Dongle

    Note over D: paired-flag=1 → 只开 page scan
    U->>D: Page（手柄自己发起）
    U-->>D: ACL 建立（BT_STATUS_FIRST_CONNECTED）
    Note over D: 停 inquiry、窗口关闭
    U-->>D: Link Key 鉴权（不触发 SSP）
    D-->>U: BT_STATUS_ENCRY_COMPLETE
    Note over D: new_pair=0 → 不主动开 HID
    U->>D: L2CAP 打开 HID Control (PSM 0x11)
    U->>D: L2CAP 打开 HID Interrupt (PSM 0x13)
    D->>U: 0x31/0x39 流开始
```

要点：重连**不需要** `new_pair`，也不需要 SSP；手柄自己开 HID 通道。

## 5. 断开后自动恢复（v16.5 起已对齐 BL616）

```mermaid
flowchart TD
    A[BT_STATUS_FIRST_DISCONNECT] --> B[bt_reset_connection：<br/>清 cid/队列/flags，复位看门狗]
    B --> C[bt_arm_scan_window：<br/>scan_fail=0，重开 4s 回连窗口]
    C --> D{4s 内手柄 Page 回来？}
    D -- 是 --> E[连上（最常见）]
    D -- 否 --> F[inquiry（6.4s）<br/>对齐 DualSense 名字则主动 Page]
    F --> G{连上？}
    G -- 否 --> H[retry 1/2（再 6.4s）]
    H --> I{连上？}
    I -- 否 --> J[inquiry stop（2 fails）<br/>只留 page scan 等待]
    I -- 是 --> E
    G -- 是 --> E
```

> 关键：**每次断开都要重新开窗口**。
> 早期版本的窗口定时器是周期的（每 4s 重复），看上去“自动就会重试”；
> 改成一次性后若不重新 arm，就会变成“只有开机那一次会 inquiry”。

### 实测时序（v16.6）

```
00:00:33.865  HID closed → DISCONNECTION_COMPLETE 0x13
00:00:37.873  page-scan window expired -> inquiry      (+4.0 s)
00:00:44.277  INQUIRY_COMPLETE → inquiry retry 1/2   (+6.4 s)
00:00:50.711  INQUIRY_COMPLETE → inquiry stop (2 fails)
00:00:43.873  USB deferred disconnect → usb_pause    (+≈10 s，且仅一次)
```

## 6. 电源键行为（`app_main.c`）

| 操作 | 动作 | 效果 |
|---|---|---|
| **单击** | `bt_start_pairing()` | 清残留 + 重置 `s_scan_fail` + 立刻 inquiry（找新手柄） |
| **双击** | `ds5_bt_clear_bonds()` | 当前手柄 MAC 入黑名单 → `USER_CTRL_POWER_OFF` 真断开 → `vm_eraser()` 清 link key → `paired-flag=0` |
| **长按** | `key_long()` | 目前仅打印日志（预留） |

> 清配对后手柄会**立即关机**（POWER_OFF 是有效的 HCI Disconnect）。
> 再次使用需按 **PS + Create** 让手柄进入可被发现状态，dongle 会 inquiry 扫到它。

## 7. 黑名单（对齐 BL616 `DS5_BLK`）

| 项 | 值 |
|---|---|
| 容量 | 8 个 MAC（FIFO，满了淘汰最旧） |
| 写入时机 | 清配对时把当前手柄 MAC 加入 |
| 移除时机 | dongle **主动**连接成功该 MAC 时移除（即用户明确要重新配对） |
| 作用 | 清配对后，手柄仅按 PS 重新连接会被拒（避免"按 PS 就配对上了"） |

## 8. 与模式切换的关系（重要）

模式切换**不走 BT 配对流程**：热重枚举只拆 USB（`usb_pause(1)`），
BT 链路保持不动，因此：

- 手柄不掉线、不关机、不需要重连；
- `paired-flag` / 黑名单 / link key 全部不受影响。

详见 `audio_pipeline_conclusions.md` §11.16。

## 9. 典型时序（实测日志片段）

```
# 已配对开机
[00:00:00.821] bonded: page-scan only for 4000 ms
[00:00:02.903] HCI_EVENT_CONNECTION_COMPLETE: 0x0     ← 手柄自己 Page 上来（约 2s）
[00:00:02.985] BT_STATUS_ENCRY_COMPLETE
[00:00:03.005] L2CAP opened: psm=0x11                   ← 手柄开 HID
[00:00:03.033] L2CAP opened: psm=0x13
[00:00:03.108] Connected DS5 Controller

# 无配对开机（4s 窗口过期后转 inquiry）
[00:00:04.828] page-scan window expired -> inquiry
[00:00:04.834] searching for DualSense
[00:00:04.983] HCI_EVENT_CONNECTION_COMPLETE: 0x0
[00:00:04.995] inquiry cancel requested after ACL connection
```
