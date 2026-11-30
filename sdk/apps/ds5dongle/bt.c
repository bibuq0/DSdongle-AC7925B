//*********************************************************************************//
//                                头文件与日志配置                                 //
//*********************************************************************************//

#include "app_config.h"
#include "system/includes.h"

#include "app_core.h"
#include "bt.h"
#include "btstack/avctp_user.h"
#include "btstack/bluetooth.h"
#include "btstack/btstack_task.h"
#include "classic/hci_lmp.h"
#include "btcontroller_modules.h"
#include "event/bt_event.h"
#include "hci_event.h"
#include "ibtstack.h"
#include "queue.h"
#include "gpio.h"
#include "vm.h"

void ds5_bt_clear_bonds(void);

#define LOG_TAG             "[AC7925B_BT]"
#define LOG_ERROR_ENABLE
#define LOG_WARN_ENABLE
#define LOG_INFO_ENABLE
#define LOG_DEBUG_ENABLE
#include "debug.h"
#include "ds5_bt.h"
#include "crc.h"
#include "ble/hci_ll.h"

//*********************************************************************************//
//                                 常量与状态定义                                    //
//*********************************************************************************//

#define MTU_CONTROL                          0xffff
#define MTU_INTERRUPT                        0xffff
/* 对齐 BL616 的 BT_INQUIRY_LEN=5（5*1.28s = 6.4s）：
 * 当年用 30（38.4s）会让两轮重试拖到 81 秒。*/
#define DS5_INQUIRY_LENGTH                   5   /* 5 * 1.28 s = 6.4 s */

// FM8625H RF Switch VCTL Pin
#define RF_SWITCH_VCTL_PIN                   IO_PORTA_14
#define RF_INT                               0    // 内部天线
#define RF_EXT                               1    // 外部天线

static bool bt_ready;
static bool bt_searching;
static bool bt_acl_connected;
static bool new_pair;
static bd_addr_t current_device_addr;
static u16 hid_control_cid;
static u16 hid_interrupt_cid;
static bool hid_control_pending;    // Control 通道创建请求已提交，等待结果，防止 CID 未返回时重复创建
static bool hid_interrupt_pending;  // Interrupt 通道创建请求已提交，等待结果，防止 CID 未返回时重复创建

/* ---- 链路自愈看门狗（对标 BL616 的 AUDIO_SEND_FAIL_MAX 思路）----
 * bt_hid_interrupt_send() 返回 void，无法得知发送失败；连接正常时 DS5 会持续
 * 上报输入，因此用"输入静默"作为链路死亡的等价判据：超过阈值无输入即主动断开，
 * 交给既有的重连流程恢复。 */
#define BT_INPUT_SILENCE_MS   3000
/* BT 发送延迟统计日志：串口打印会打断音频（30ms 空档），release 默认关闭 */
#ifndef BT_TX_LAT_LOG
#define BT_TX_LAT_LOG 0
#endif

static volatile u32 s_last_input_ms;
static u8 s_link_watch_armed;
static void *s_link_watch_timer;

/* 连接建立时复位看门狗基准：否则重连后
 * 会用上一次会话的时间戳判定“已经 N 秒无输入”，
 * 把刚连上的手柄立即踢掉（实测 214550 ms）。*/
void bt_link_watchdog_reset(void)
{
    s_last_input_ms = sys_timer_get_ms();
    s_link_watch_armed = 0;
}

static void bt_link_watchdog(void *priv)
{
    (void)priv;
    if (!hid_interrupt_cid || !s_link_watch_armed) {
        return;
    }
    u32 now = sys_timer_get_ms();
    if ((u32)(now - s_last_input_ms) > BT_INPUT_SILENCE_MS) {
        log_error("BT link watchdog: %u ms without input, forcing disconnect",
                  (unsigned)(now - s_last_input_ms));
        s_link_watch_armed = 0;
        bt_cmd_prepare(USER_CTRL_DISCONNECTION_HCI,
                       sizeof(current_device_addr), current_device_addr);
    }
}
static queue_t interrupt_queue;
static queue_t control_queue;

typedef struct
{
    u8 data[640];
    size_t len;
    u32 ts_ms;      /* 入队时间，用于测量 0x39 从入队到真正发出的延迟 */
} interrupt_element;

typedef struct
{
    u8 data[65]; // HIDProfile + Data
    size_t len;
} control_element;

static const char ds5_device_name[] = "DualSense Wireless Controller";

static void l2cap_packet_handler(u8 packet_type, u16 channel,
                                 u8 *packet, u16 size);

//*********************************************************************************//
//                               连接管理与线程投递                                   //
//*********************************************************************************//

/* Inquiry searches for peers; page scan lets a paired controller reconnect.
 * Call only after stack init and with bt_searching cleared.
 * Raw HID ACL connections need their own state; the SDK's profile-based
 * connection count is not sufficient to decide whether to start scanning. */

/* ===== 是否已有配对过的手柄（持久化）=====
 * 用途：没有已配对设备时，允许"手柄自己 page 过来"完成配对（PS+Create 即可，
 * 不必再按电源键）；已有配对时，拒绝陌生手柄的 PS-only 回连。
 * 清配对（电源键双击）会把它清 0。*/
#ifndef DS5_BOND_CFG_ID
#define DS5_BOND_CFG_ID   (CFG_USER_DEFINE_BEGIN + 5)
#endif

static u8 s_have_bond;
/* 拒绝了陌生设备后，等 ACL 断开再主动 inquiry 探一次：
 * 若对端处于 PS+Create（可被发现）就能扫到并作为 outgoing 配对。*/
static u8 s_pair_probe;

static void ds5_bond_flag_load(void)
{
    u8 v = 0;
    s_have_bond = (syscfg_read(DS5_BOND_CFG_ID, &v, 1) == 1 && v) ? 1 : 0;
    log_info("paired-flag = %u", s_have_bond);
}

static void ds5_bond_flag_set(u8 on);

void ds5_bond_flag_confirm(void)
{
    if (!s_have_bond) {
        ds5_bond_flag_set(1);
        log_info("paired-flag set (first controller)");
    }
}

static void ds5_bond_flag_set(u8 on)
{
    s_have_bond = on ? 1 : 0;
    syscfg_write(DS5_BOND_CFG_ID, &s_have_bond, 1);
}


/* ===== 持久化黑名单（对齐 BL616 bt_hid_host.c 的 DS5_BLK）=====
 * 清配对（电源键双击）时把当前手柄 MAC 追加进来。
 * 效果：该手柄之后"PS 单击回连"会被拒绝，必须进入 PS+Share 配对模式
 * 并由我们主动 inquiry 连上（成功配对后自动从黑名单移除）。*/
#define DS5_BL_MAX        8
#define DS5_BL_CFG_ID     (CFG_USER_DEFINE_BEGIN + 6)

static u8 s_bl[DS5_BL_MAX][6];
static u8 s_bl_cnt;
static u8 s_peer_addr[6];        /* 最近一次连接的远端地址 */
static u8 s_repair_accept;       /* 本次连接是“链接密钥丢失后的重新配对” */
static u16 bt_pair_scan_timer_id;
static u8 s_scan_fail;      /* 连续 inquiry 失败次数（BL616 MAX_SCAN_RETRIES=2）*/
static u8 s_reconn_win;     /* 正在 page-scan-only 回连窗口 */
#define DS5_RECONNECT_WIN_MS  4000   /* BL616 RECONNECT_TIMEOUT_MS */
#define DS5_MAX_SCAN_RETRIES  2
static void ds5_bl_remove(const u8 *addr);

static void ds5_bl_load(void)
{
    u8 v = 0;
    s_bl_cnt = (syscfg_read(DS5_BL_CFG_ID, &v, 1) == 1) ? v : 0;
    if (s_bl_cnt > DS5_BL_MAX) {
        s_bl_cnt = 0;
    }
    if (s_bl_cnt) {
        syscfg_read(DS5_BL_CFG_ID + 1, (u8 *)s_bl, s_bl_cnt * 6);
    }
    log_info("blacklist: %u entries", (unsigned)s_bl_cnt);
}

static void ds5_bl_save(void)
{
    u8 v = s_bl_cnt;
    syscfg_write(DS5_BL_CFG_ID, &v, 1);
    if (s_bl_cnt) {
        syscfg_write(DS5_BL_CFG_ID + 1, (u8 *)s_bl, s_bl_cnt * 6);
    }
}

void ds5_bl_remove_peer(void)
{
    if (new_pair) {
        ds5_bl_remove(s_peer_addr);
    }
}

static int ds5_bl_find(const u8 *addr)
{
    u8 i;
    if (!addr) {
        return -1;
    }
    for (i = 0; i < s_bl_cnt; i++) {
        if (!memcmp(s_bl[i], addr, 6)) {
            return i;
        }
    }
    return -1;
}

static void ds5_bl_add(const u8 *addr)
{
    if (!addr || ds5_bl_find(addr) >= 0) {
        return;
    }
    if (s_bl_cnt >= DS5_BL_MAX) {          /* 满了淘汰最旧 */
        memmove(s_bl[0], s_bl[1], (DS5_BL_MAX - 1) * 6);
        s_bl_cnt = DS5_BL_MAX - 1;
    }
    memcpy(s_bl[s_bl_cnt], addr, 6);
    s_bl_cnt++;
    ds5_bl_save();
    log_info("blacklist add -> %u entries", (unsigned)s_bl_cnt);
}

static void ds5_bl_remove(const u8 *addr)
{
    int i = ds5_bl_find(addr);
    if (i < 0) {
        return;
    }
    if (i < s_bl_cnt - 1) {
        memmove(s_bl[i], s_bl[i + 1], (s_bl_cnt - 1 - i) * 6);
    }
    s_bl_cnt--;
    ds5_bl_save();
    log_info("blacklist remove -> %u entries", (unsigned)s_bl_cnt);
}


/* BL616 的 IDLE 自动扫描：空闲时周期性 inquiry，让 PS+Share 的手柄
 * 无需按键即可被扫到并配对；已连接/正在扫描时 bt_start_inquiry() 自己会跳过。*/
/* 对齐 BL616 BT task 的开机/重连流程：
 *   有配对记录 -> page-scan 独占 4 s（等手柄回连）
 *   4 s 没连上 / 无配对记录 -> inquiry（PS+Create 才扫得到）
 * inquiry 连续失败 DS5_MAX_SCAN_RETRIES 次后停止主动扫描，只留 page scan；
 * 按电源键（bt_start_pairing）会把计数清零并重新 inquiry。*/
static void bt_pair_scan_timer(void *priv)
{
    (void)priv;

    /* sys_timer_add 是周期定时器：先删掉自己，做成一次性。*/
    if (bt_pair_scan_timer_id) {
        sys_timer_del(bt_pair_scan_timer_id);
        bt_pair_scan_timer_id = 0;
    }

    if (!bt_ready || bt_acl_connected || new_pair) {
        return;
    }
    if (bt_get_total_connect_dev()) {
        return;
    }

    if (s_reconn_win) {
        s_reconn_win = 0;
        log_info("page-scan window expired -> inquiry");
    }

    if (s_scan_fail >= DS5_MAX_SCAN_RETRIES) {
        return;             /* 已达上限：只靠 page scan 等已配对设备 */
    }
    bt_start_inquiry();
}

static void bt_enable_reconnect(void) {
    if (bt_acl_connected || new_pair || bt_get_total_connect_dev()) {
        return;
    }

    u32 scan_ret = bt_cmd_prepare(USER_CTRL_WRITE_SCAN_ENABLE, 0, NULL);
    u32 conn_ret = bt_cmd_prepare(USER_CTRL_WRITE_CONN_ENABLE, 0, NULL);
    log_info("restore reconnect scan: discoverable_ret=0x%x connectable_ret=0x%x",
             scan_ret, conn_ret);
}

/* 每次断开/连接失败都重新开一个回连窗口（对齐 BL616：
 * scan_fail_count 清零 -> 4s page scan -> inquiry（最多 2 轮））。
 * 不能只在开机时 arm 一次：否则断开后永远不会再 inquiry。*/
void bt_arm_scan_window(void)
{
    s_scan_fail = 0;
    s_reconn_win = 1;
    if (!bt_pair_scan_timer_id) {
        bt_pair_scan_timer_id = sys_timer_add(NULL, bt_pair_scan_timer,
                                              DS5_RECONNECT_WIN_MS);
    }
    bt_enable_reconnect();
}

static void bt_stop_inquiry(void) {
    if (!bt_searching) {
        return;
    }

    /* An incoming ACL can complete while our inquiry is still running.
     * Clearing the application flag alone leaves its controller timers live. */
    u32 ret = bt_emitter_cmd_prepare(USER_CTRL_INQUIRY_CANCEL, 0, NULL);
    if (ret) {
        log_error("cancel inquiry command failed: 0x%x", ret);
        return; /* Keep the flag so the next connection event can retry. */
    }
    bt_searching = false;
    log_info("inquiry cancel requested after ACL connection");
}

static void bt_reset_connection(void) {
    bt_searching = false;
    bt_acl_connected = false;
    new_pair = false;
    hid_control_cid = 0;
    hid_interrupt_cid = 0;
    s_link_watch_armed = 0;          /* 等下次输入再重新武装 */
    hid_control_pending = false;
    hid_interrupt_pending = false;
    queue_reset(&control_queue);
    queue_reset(&interrupt_queue);
    /* 断开后重新开回连窗口：4s page scan -> inquiry（2 轮） */
    bt_arm_scan_window();
}

/* sys_event 不在 btstack task 上，首次 register/create 需要投递过去。 */
static int btstack_post_callback(void (*callback)(void *), void *priv) {
    int msg[] = {(int) callback, 1, (int) priv};

    return os_taskq_post_type("btstack", Q_CALLBACK, ARRAY_SIZE(msg), msg);
}

//*********************************************************************************//
//                              HID / L2CAP 通道管理                                //
//*********************************************************************************//

static void bt_l2cap_register_services(void *priv) {
    (void) priv;

    l2cap_register_service(l2cap_packet_handler,
                           PSM_HID_CONTROL, MTU_CONTROL);
    l2cap_register_service(l2cap_packet_handler,
                           PSM_HID_INTERRUPT, MTU_INTERRUPT);
    log_info("HID L2CAP services registered");
}

static void bt_l2cap_open_control(void *priv) {
    (void) priv;

    if (!new_pair || hid_control_cid || hid_control_pending) {
        return;
    }

    /* Track pending separately; take the local CID from CHANNEL_OPENED.
     * Set this before calling in case the stack dispatches synchronously. */
    hid_control_pending = true;
    u16 queued = l2cap_create_channel(l2cap_packet_handler,
                                           current_device_addr,
                                           PSM_HID_CONTROL,
                                           MTU_CONTROL);

    if (queued) {
        log_info("opening HID Control, waiting for channel-opened event");
    } else {
        hid_control_pending = false;
        log_error("HID Control create request failed");
    }
}

static void bt_l2cap_handle_channel_opened(const u8 *packet, u16 size) {
    /* The fields used here fit in the 21-byte base event, including
     * remote_mtu at offsets 19..20; trailing extension fields are optional. */
    if (size < 21) {
        log_error("short L2CAP channel-opened event: %d", size);
        return;
    }

    u8 status = l2cap_event_channel_opened_get_status(packet);
    u16 psm = l2cap_event_channel_opened_get_psm(packet);
    u16 local_cid = l2cap_event_channel_opened_get_local_cid(packet);

    log_info("L2CAP opened: size=%u psm=0x%x status=0x%x cid=0x%x",
             size, psm, status, local_cid);
    if (psm == PSM_HID_CONTROL) {
        hid_control_pending = false;
    } else if (psm == PSM_HID_INTERRUPT) {
        hid_interrupt_pending = false;
    }

    if (status) {
        log_error("Open failed psm=0x%04X status=0x%02X", psm, status);
        bt_cmd_prepare(USER_CTRL_DISCONNECTION_HCI,
                       sizeof(current_device_addr), current_device_addr);
        return;
    }

    if (psm == PSM_HID_CONTROL) {
        log_info("HID Control opened cid=0x%04X", local_cid);
        hid_control_cid = local_cid;
        const u16 mtu = l2cap_get_remote_mtu_for_local_cid(hid_control_cid);
        log_info("Remote Control MTU: %d", mtu);

        if (new_pair && !hid_interrupt_cid && !hid_interrupt_pending) {
            log_info("[L2CAP] Opening interrupt channel");
            hid_interrupt_pending = true;
            if (!l2cap_create_channel(l2cap_packet_handler, current_device_addr,
                                      PSM_HID_INTERRUPT, MTU_INTERRUPT)) {
                hid_interrupt_pending = false;
                log_error("HID Interrupt create request failed");
            }
        }
    } else if (psm == PSM_HID_INTERRUPT) {
        hid_interrupt_cid = local_cid;
        log_info("HID Interrupt opened cid=0x%04X", local_cid);
        bt_link_watchdog_reset();   /* 新会话开始：重置看门狗基准 */

        ds5_on_connected();
    }
}

static void bt_l2cap_handle_channel_closed(const u8 *packet, u16 size) {
    if (size < 4) {
        return;
    }

    u16 local_cid = l2cap_event_channel_closed_get_local_cid(packet);
    if (local_cid == hid_control_cid) {
        hid_control_cid = 0;
        queue_reset(&control_queue);
        log_info("HID Control closed");
    }
    if (local_cid == hid_interrupt_cid) {
        hid_interrupt_cid = 0;
        queue_reset(&interrupt_queue);
        log_info("HID Interrupt closed");
    }
}

static void bt_l2cap_handle_incoming(const u8 *packet, u16 size) {
    if (size < 16) {
        return;
    }

    u16 psm = l2cap_event_incoming_connection_get_psm(packet);
    u16 local_cid = l2cap_event_incoming_connection_get_local_cid(packet);
    u16 *cid;

    if (psm == PSM_HID_CONTROL) {
        cid = &hid_control_cid;
    } else if (psm == PSM_HID_INTERRUPT) {
        cid = &hid_interrupt_cid;
    } else {
        l2cap_decline_connection(
            local_cid, L2CAP_CONNECTION_REFUSED_RESOURCES);
        return;
    }

    if (*cid) {
        log_info("decline duplicate HID PSM 0x%x", psm);
        l2cap_decline_connection(
            local_cid, L2CAP_CONNECTION_REFUSED_RESOURCES);
        return;
    }

    *cid = local_cid;
    l2cap_accept_connection(local_cid);
    log_info("accept incoming HID PSM 0x%x, cid 0x%x", psm, local_cid);
}

static void bt_l2cap_handle_credits(const u8 *packet, u16 size)
{
    if (size < 5) {
        log_error("short L2CAP credits event: %u", size);
        return;
    }

    u16 local_cid = l2cap_event_can_send_now_get_local_cid(packet);
    if (local_cid == hid_control_cid)
    {
        control_element pkt;
        bool sent = false;
        if (queue_peek(&control_queue, &pkt))
        {
            // log_debug("L2CAP credits: send control cid=0x%04X", local_cid);
            int status = l2cap_send(local_cid, pkt.data, (u16)pkt.len);
            if (status == 0)
            {
                queue_pop(&control_queue, NULL);
                sent = true;
            } else
            {
                log_error("L2CAP control send failed: %d", status);
            }
        }
        if (sent && queue_count(&control_queue))
        {
            stack_handout_credit(1);
        }
    }else if (local_cid == hid_interrupt_cid)
    {
        interrupt_element pkt;
        bool sent = false;
        if (queue_peek(&interrupt_queue, &pkt))
        {
            // log_debug("L2CAP credits: send interrupt cid=0x%04X", local_cid);
            int status = l2cap_send(local_cid, pkt.data, (u16)pkt.len);
            if (status == 0)
            {
                /* 测量音频报告在 BT 队列里的滞留时间：若偶发 >25ms，
                 * 说明"停顿+爆音"来自 BT 发送链路而不是编码。*/
                u32 dt = sys_timer_get_ms() - pkt.ts_ms;
                static u32 s_lat_max, s_lat_n, s_lat_cnt;
                if (dt > s_lat_max) {
                    s_lat_max = dt;
                }
#if BT_TX_LAT_LOG
                if (dt >= 25) {
                    s_lat_cnt++;
                    log_error("bt tx latency %ums (count=%u)", (unsigned)dt, (unsigned)s_lat_cnt);
                }
                if (++s_lat_n >= 500) {
                    log_info("bt tx latency max=%ums n=%u", (unsigned)s_lat_max, (unsigned)s_lat_n);
                    s_lat_n = 0;
                    s_lat_max = 0;
                }
#else
                (void)dt;
                (void)s_lat_cnt;
#endif
                queue_pop(&interrupt_queue, NULL);
                sent = true;
            } else
            {
                log_error("L2CAP interrupt send failed: %d", status);
            }
        }
        if (sent && queue_count(&interrupt_queue))
        {
            stack_handout_credit(1);
        }
    }
}

static void l2cap_packet_handler(u8 packet_type, u16 channel,
                                 u8 *packet, u16 size) {
    if (!packet || !size) {
        return;
    }
    if (packet_type == L2CAP_DATA_PACKET) {
        if (channel == hid_interrupt_cid) {
            s_last_input_ms = sys_timer_get_ms();
            s_link_watch_armed = 1;
            ds5_hid_input_report(packet, size);
        } else if (channel == hid_control_cid) {
            ds5_hid_control_data(packet, size);
        } else {
            log_info("data on unknown L2CAP cid 0x%x", channel);
        }
        return;
    }

    if (packet_type != HCI_EVENT_PACKET) {
        return;
    }

    switch (packet[0]) {
        case L2CAP_EVENT_CHANNEL_OPENED:
            bt_l2cap_handle_channel_opened(packet, size);
            break;
        case L2CAP_EVENT_CHANNEL_CLOSED:
            bt_l2cap_handle_channel_closed(packet, size);
            break;
        case L2CAP_EVENT_INCOMING_CONNECTION:
            bt_l2cap_handle_incoming(packet, size);
            break;
        case L2CAP_EVENT_CREDITS:
            bt_l2cap_handle_credits(packet, size);
            break;
        default:
            break;
    }
}

//*********************************************************************************//
//                               设备搜索与名称回调                                   //
//*********************************************************************************//

static u8 bt_ds5_inquiry_result(char *name, u8 name_len, u8 *addr,
                                u32 dev_class, char rssi) {
    /* Results queued before cancellation must not start a second page. */
    if (bt_acl_connected) {
        return FALSE;
    }
    char display_name[64] = {0};
    u8 copy_len = name_len;

    if (copy_len >= sizeof(display_name)) {
        copy_len = sizeof(display_name) - 1;
    }
    if (name && copy_len) {
        memcpy(display_name, name, copy_len);
    }

    log_info("inquiry: %s, class 0x%x, rssi %d",
             name ? display_name : "<no name>", dev_class, rssi);
    put_buf(addr, 6);

    if (!name || name_len != sizeof(ds5_device_name) - 1 ||
        memcmp(name, ds5_device_name, sizeof(ds5_device_name) - 1)) {
        return FALSE;
    }

    log_info("DualSense found, start Classic connection");
    bt_searching = false;
    new_pair = true;
    memcpy(current_device_addr, addr, sizeof(current_device_addr));
    lmp_set_sniff_establish_by_remote(1);

    /* 返回 TRUE 会让杰理 emitter 停止 Inquiry 并直接 Page 当前设备。 */
    return TRUE;
}

/* 短按按键触发：清掉上次配对/连接残留，强制重新搜索 */
void bt_start_pairing(void)
{
    bt_searching = false;
    new_pair = false;
    s_scan_fail = 0;        /* 用户显式要求配对：重新武装 inquiry */
    s_reconn_win = 0;
    bt_acl_connected = false;
    log_info("manual pairing start");
    bt_start_inquiry();
}

void bt_start_inquiry(void) {    u8 inquiry_length = DS5_INQUIRY_LENGTH;

    u8 connected = bt_get_total_connect_dev();
    if (!bt_ready || bt_searching || bt_acl_connected || connected || new_pair) {
        log_info("inquiry skipped: ready=%u searching=%u connected=%u pairing=%u",
                 bt_ready, bt_searching, bt_acl_connected || connected, new_pair);
        return;
    }

    bt_searching = true;
    if (bt_cmd_prepare(USER_CTRL_SEARCH_DEVICE, sizeof(inquiry_length), &inquiry_length)) {
        bt_searching = false;
        log_error("start inquiry command failed");
        bt_enable_reconnect();
        return;
    }

    log_info("searching for DualSense");
}

static void bt_read_remote_name(u8 status, u8 *addr, u8 *name) {
    if (status) {
        log_info("read remote name failed: %d", status);
        return;
    }

    log_info("remote name: %s", name);
    put_buf(addr, 6);
}

//*********************************************************************************//
//                              FM8625H RF 开关控制                                 //
//*********************************************************************************//

/**
 * @brief rf_switch_gpio_init - 初始化 RF 开关控制 GPIO
 */
static void rf_switch_gpio_init(void) {
    gpio_set_pull_up(RF_SWITCH_VCTL_PIN, 0);                    // 关闭上拉
    gpio_set_pull_down(RF_SWITCH_VCTL_PIN, 0);                  // 关闭下拉
    gpio_set_die(RF_SWITCH_VCTL_PIN, 1);                        // 数字 IO 使能
    gpio_set_hd(RF_SWITCH_VCTL_PIN, GPIO_DRIVE_STRENGTH_8p0mA); // 设置驱动能力
    log_info("RF Switch GPIO initialized on IO_PORTA_14");
}

/**
 * @brief switch_ext_rf - 切换内部/外部天线
 * @param use_external: 0 = RF_INT (内部天线), 1 = RF_EXT (外部天线)
 *
 * FM8625H VCTL 控制逻辑：
 * - VCTL = 0: RF信号从 RF_INT1 (pin 1) 输出到 ANT_CTRL (pin 6)
 * - VCTL = 1: RF信号从 RF_EXT (pin 3) 输出到 ANT_CTRL (pin 6)
 */
void switch_ext_rf(int use_external) {
    if (use_external) {
        gpio_direction_output(RF_SWITCH_VCTL_PIN, 1);  // 切换到外部天线
        log_info("RF Switch: External Antenna (RF_EXT)");
    } else {
        gpio_direction_output(RF_SWITCH_VCTL_PIN, 0);  // 切换到内部天线
        log_info("RF Switch: Internal Antenna (RF_INT)");
    }
}

//*********************************************************************************//
//                                   蓝牙初始化                                      //
//*********************************************************************************//

static int bt_init(void) {
    queue_init(&interrupt_queue, sizeof(interrupt_element),10);
    queue_init(&control_queue, sizeof(control_element),10);

    if (!s_link_watch_timer) {
        s_link_watch_timer = sys_timer_add(NULL, bt_link_watchdog, 1000);
    }

    // bt_max_pwr_set(10, 5, 8, 10);
    bt_max_pwr_set(10, 10, 10, 10);

    bt_set_user_ctrl_conn_num(1);

    /* Enable EDR 3 Mbps so full DualSense input reports can fit in 3-DH1. */
    set_bt_data_rate_acl_3mbs_mode(1);
    set_bt_enhanced_power_control(1);

    bt_set_page_timeout_value(8000);
    bt_set_super_timeout_value(8000);

    bt_set_simple_pair_param(3, 0, 2);
    lmp_set_sniff_disable();

#if TCFG_BT_RF_USE_EXT_PA_ENABLE
    extern void bt_rf_PA_control_io_remap(u16 tx_io, u16 rx_io);
    bt_rf_PA_control_io_remap(TCFG_RF_PA_TX_PORT, TCFG_RF_PA_RX_PORT);
    bt_set_rxtx_status_enable(1);
#endif

    /* 初始化 FM8625H RF 开关 GPIO 并设置默认使用内部天线 */
    rf_switch_gpio_init();
    switch_ext_rf(RF_EXT);

    bt_read_remote_name_handle_register(bt_read_remote_name);
    bt_emitter_set_enable_flag(1);

    bt_change_hci_class_type(BD_CLASS_REMOTE_CONTROL);

    log_info("btstack init");
    return btstack_init();
}

//*********************************************************************************//
//                                  蓝牙事件处理                                     //
//*********************************************************************************//

static int bt_connection_status_event_handler(void *evt) {
    struct bt_event *bt = (struct bt_event *) evt;

    switch (bt->event) {
        case BT_STATUS_INIT_OK:
            log_info("BT_STATUS_INIT_OK");
            ds5_bond_flag_load();
            ds5_bl_load();

            bt_ready = true;
            bt_inquiry_result_handle_register(bt_ds5_inquiry_result);
            bt_set_emitter_pin_code_flag(0);
            if (btstack_post_callback(bt_l2cap_register_services, NULL)) {
                log_error("post HID service registration failed");
            }
            /* 对齐 BL616：先只开 page scan 等已配对设备回连；
             * 无配对记录则直接 inquiry。陌生设备靠黑名单 + SSP 拒绝。*/
            bt_enable_reconnect();
            s_scan_fail = 0;
            if (s_have_bond) {
                s_reconn_win = 1;
                log_info("bonded: page-scan only for %d ms",
                         DS5_RECONNECT_WIN_MS);
                if (!bt_pair_scan_timer_id) {
                    bt_pair_scan_timer_id = sys_timer_add(NULL, bt_pair_scan_timer,
                                                          DS5_RECONNECT_WIN_MS);
                }
            } else {
                s_reconn_win = 0;
                log_info("no bonded device -> inquiry");
                bt_start_inquiry();
            }
            break;
        case BT_STATUS_FIRST_CONNECTED:
            log_info("BT_STATUS_FIRST_CONNECTED");
            put_buf(bt->args, 6);
            memcpy(s_peer_addr, bt->args, 6);
            s_scan_fail = 0;
            s_reconn_win = 0;
            bt_acl_connected = true;
            bt_stop_inquiry();
            memcpy(current_device_addr, bt->args,
                   sizeof(current_device_addr));
            break;
        case BT_STATUS_ENCRY_COMPLETE:
            log_info("BT_STATUS_ENCRY_COMPLETE");
            bt_acl_connected = true;
            bt_stop_inquiry();
            if (s_repair_accept) {
                /* 链接密钥丢失后的重新配对已完成：补存 bond，
                 * 并把该 MAC 从黑名单移除（已恢复可用）。*/
                s_repair_accept = 0;
                ds5_bond_flag_set(1);
                ds5_bl_remove(s_peer_addr);
                memcpy(current_device_addr, s_peer_addr, sizeof(current_device_addr));
                log_info("re-pair complete: bond saved");
            }
            if (new_pair) {
                if (btstack_post_callback(bt_l2cap_open_control, NULL)) {
                    log_error("post HID Control connection failed");
                }
            } else {
                log_info("automatic reconnect: wait for incoming HID channels");
            }
            break;
        case BT_STATUS_FIRST_DISCONNECT:
            log_info("BT_STATUS_FIRST_DISCONNECT");
            bt_reset_connection();
            break;
        default:
            break;
    }

    return FALSE;
}

static int bt_hci_event_handler(void *evt) {
    struct bt_event *bt = (struct bt_event *) evt;

    log_info("HCI event=0x%x value=0x%x", bt->event, bt->value);

    switch (bt->event) {
        case HCI_EVENT_INQUIRY_COMPLETE:
            log_info("HCI_EVENT_INQUIRY_COMPLETE: 0x%x", bt->value);
            bt_searching = false;
            bt_enable_reconnect();
            /* 没连上 = 本轮失败；BL616 最多试 2 次就停止主动扫描 */
            if (!bt_acl_connected && !new_pair) {
                s_scan_fail++;
                if (s_scan_fail < DS5_MAX_SCAN_RETRIES) {
                    log_info("inquiry retry %u/%u",
                             (unsigned)s_scan_fail, DS5_MAX_SCAN_RETRIES);
                    bt_start_inquiry();
                } else {
                    log_info("inquiry stop (%u fails) -> page scan only",
                             (unsigned)s_scan_fail);
                }
            }
            break;
        case HCI_EVENT_USER_CONFIRMATION_REQUEST: {
            /* 对齐 BL616 的 outgoing/incoming 分离：
             * 只有"我们主动 inquiry 找到并连上"的手柄才算显式配对；
             * 手柄自己 page 过来的（PS 单击）若是未配对设备，会走到这里，
             * 一律拒绝——否则按一下 PS 就能把陌生手柄配进来。
             * 已配对的手柄回连不会触发 SSP（直接用 link key）。*/
            /* 对齐 BL616：只有我们主动 inquiry 连上的才算显式配对。*/
            u8 blacklisted = (ds5_bl_find(s_peer_addr) >= 0);
            /* 放行两种情况：
             * 1) 我们主动 inquiry 找到并连上的（new_pair=1）——显式配对；
             * 2) 对端不在黑名单，但链接密钥丢失导致走到 SSP。
             *    典型场景：刚烧录固件（download.bat 会重写 VM，手柄还记得我们但
             *    我们已没有 link key）。若拒绝，用户必须先“清配对”才能重配。
             *    注意：清配对后该 MAC 已进黑名单，仍会被拒绝（保持原设计）。*/
            /* 区分两种“链接密钥丢失”：
             * - paired-flag=1（刚烧录，VM 被 download.bat 重写）→ 允许按 PS 自动重配；
             * - paired-flag=0（双击电源键清配对，用户明确要忘掉该手柄）→ 必须 PS+Create。
             * 注意：清配对时 vm_eraser() 会把黑名单一起擦掉，
             * 所以不能只用 blacklist 判断（否则双击后按 PS 就能配）。*/
            u8 accept = new_pair || (!blacklisted && s_have_bond);
            if (accept && !new_pair) {
                /* 重新配对：等 ENCRY_COMPLETE 后补存 bond 标志与地址 */
                s_repair_accept = 1;
                memcpy(current_device_addr, s_peer_addr, sizeof(current_device_addr));
            }
            if (!accept) {
                log_info("SSP reject incoming (blacklisted=%d)", blacklisted);
            }
            u32 ret = bt_emitter_cmd_prepare(USER_CTRL_PAIR, sizeof(accept), &accept);
            log_info("SSP user confirmation: accept=%u (%s), cmd_ret=0x%x",
                     accept,
                     new_pair ? "outgoing pairing"
                              : (accept ? "re-pair (link key lost)" : "incoming rejected"),
                     ret);
            break;
        }
        case HCI_EVENT_CONNECTION_COMPLETE:
            log_info("HCI_EVENT_CONNECTION_COMPLETE: 0x%x", bt->value);
            if (bt->value) {
                bt_reset_connection();
            } else {
                bt_acl_connected = true;
                bt_stop_inquiry();
            }
            break;
        case HCI_EVENT_DISCONNECTION_COMPLETE:
            log_info("HCI_EVENT_DISCONNECTION_COMPLETE: 0x%x", bt->value);
            ds5_on_disconnected();
            bt_reset_connection();
            break;
        default:
            break;
    }

    return FALSE;
}

static int bt_event_handler(struct application *app, struct sys_event *event) {
    (void) app;

    if (event->type != SYS_BT_EVENT) {
        return FALSE;
    }

    switch (event->from) {
        case BT_EVENT_FROM_CON:
            bt_connection_status_event_handler(event->payload);
            return TRUE;
        case BT_EVENT_FROM_HCI:
            bt_hci_event_handler(event->payload);
            return TRUE;
        default:
            break;
    }

    return FALSE;
}

//*********************************************************************************//
//                              HID / L2CAP 对外发送接口                             //
//*********************************************************************************//

/* 链路是否还在（供模式切换时「等待真正断开」用，对齐 BL616） */
u8 ds5_bt_link_up(void)
{
    /* 只看 HID 通道：手柄关机后层栈的 ACL 标志会晚一拍清，
     * 用它判断会每次都空等满 1s（实测日志 "link still up after 1000ms"）。*/
    return (hid_control_cid || hid_interrupt_cid) ? 1 : 0;
}

void bt_hid_control_set(const u8 *data, u16 size)
{
    if (!hid_control_cid) return;
    control_element pkt;
    if (!data || size < 4 || size > sizeof(pkt.data) - 1) {
        log_error("invalid HID control report size: %u", size);
        return;
    }
    pkt.data[0] = 0x53;
    memcpy(pkt.data + 1, data, size);
    fill_feature_report_checksum(pkt.data + 1, size);
    pkt.len = 1 + size;
    if (!queue_push(&control_queue,&pkt))
    {
        log_error("bt_hid_control_set queue push failed");
        return;
    }
    stack_handout_credit(1);
}

void bt_hid_control_get(const u8 reportId)
{
    if (!hid_control_cid) return;
    log_debug("bt_hid_control_get reportId=0x%02X", reportId);

    control_element pkt;
    pkt.data[0] = 0x43;
    pkt.data[1] = reportId;
    pkt.len = 2;
    if (!queue_push(&control_queue,&pkt))
    {
        log_error("bt_hid_control_get queue push failed");
        return;
    }
    log_debug("bt_hid_control_get wake sender");
    stack_handout_credit(1);
}

/* 主动断开与手柄的 BT 链路（模式切换用：手柄掉线，需重按 PS 重连）*/

/* 清配对（对齐 BL616 的 bt_hid_host_clear_bonds()）：
 * 杰理把手柄链路密钥存在 VM 区，vm_eraser() 会一并擦掉，
 * 之后重新上电即进入"接受新手柄"状态，手柄用 PS+Create 即可重配。*/
void ds5_bt_clear_bonds(void)
{
    ds5_bond_flag_set(0);
    ds5_bl_add(current_device_addr);   /* 清配对：该手柄须 PS+Share 重配 */
    /* 先用发射器「蓝牙关闭」命令真正踢掉链路（官方发射器接口文档：
     * 断开用 user_emitter_cmd_prepare(USER_CTRL_DISCONNECTION_HCI,0,NULL)，
     * SDKWiki 流程图里已有连接时用 USER_CTRL_POWER_OFF）。*/
    log_info("kick link: USER_CTRL_POWER_OFF");
    bt_emitter_cmd_prepare(USER_CTRL_POWER_OFF, 0, NULL);
    delay_ms(600);
    log_info("clear bonds (vm erase), reboot");
    vm_eraser();
    cpu_reset();
}

static u8 ds5_bt_addr_valid(void)
{
    int i;
    for (i = 0; i < 6; i++) {
        if (current_device_addr[i]) {
            return 1;
        }
    }
    return 0;
}

/* 对齐 BL616 的 bt_conn_disconnect()：**给手柄发 HCI Disconnect（reason 0x13）**。
 * 手柄收到这个应答后会自己立刻关机（BL616 就是这样）。
 * 对比：USER_CTRL_POWER_OFF = 关本地蓝牙，不发断开包，手柄只能等 supervision
 * timeout（~5s）才发现掉线——就是「5 秒才关机」的来源。
 * 返回 0 = 已提交成功。*/
u32 ds5_bt_request_disconnect(void)
{
    u32 rc;

    /* 注：本 SDK 未导出 bt_emitter_cmd_prepare_for_addr，用 bt_cmd_prepare 带地址版本 */
    if (ds5_bt_addr_valid()) {
        rc = bt_cmd_prepare(USER_CTRL_DISCONNECTION_HCI,
                            sizeof(current_device_addr), current_device_addr);
        if (rc == 0) {
            return 0;
        }
    } else {
        rc = bt_emitter_cmd_prepare(USER_CTRL_DISCONNECTION_HCI, 0, NULL);
        if (rc == 0) {
            return 0;
        }
    }

    /* 再退一步：底层断开（跳过协议收尾）*/
    return bt_emitter_cmd_prepare(USER_CTRL_DETACH, 0, NULL);
}

/* 对齐 BL616 usb_wake.c:55 bt_power_off_controller()：
 * 给手柄发 HID 特性报告 0x08（payload[0]=0x02 电源保存控制 = 关机）。
 * 这是手柄真正受理的关机命令，比「关蓝牙」靠超时（~5s）快得多。
 * 返回 0 = 已入队（受 HID Control 通道是否存在限制）。*/
u8 ds5_bt_power_off_controller(void)
{
    u8 buf[48];

    if (!hid_control_cid) {
        return 1;
    }
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x08;      /* report id */
    buf[1] = 0x02;      /* power save control: power off */
    bt_hid_control_set(buf, sizeof(buf));
    return 0;
}

/* 最后手段：关本地蓝牙（等于拔掉链路，手柄靠超时发现）*/
u32 ds5_bt_force_radio_off(void)
{
    return bt_emitter_cmd_prepare(USER_CTRL_POWER_OFF, 0, NULL);
}

void bt_hid_interrupt_send(const u8 *data, u16 size)
{
    if (!hid_interrupt_cid) return;
    interrupt_element pkt;
    if (!data || size < 4 || size > sizeof(pkt.data) - 1) {
        log_error("invalid HID interrupt report size: %u", size);
        return;
    }
    pkt.data[0] = 0xA2;
    memcpy(pkt.data + 1, data, size);
    fill_output_report_checksum(pkt.data + 1, size);
    pkt.len = 1 + size;
    pkt.ts_ms = sys_timer_get_ms();

    /* 对齐 BL616：所有 HID 中断包都**先尝试直发 L2CAP**（音频 0x39、状态/震动 0x31），
     * 只有链路忙时才回退到 10 深队列（满则丢最旧）。
     * 之前 0x31 一律排队：震动包在队列里排队/被丢，表现为渐变卡顿。*/
    if (l2cap_send(hid_interrupt_cid, pkt.data, (u16)pkt.len) == 0)
    {
        stack_handout_credit(1);
        return;
    }
    log_debug("hid direct send busy (size=%u), fallback to queue", (unsigned)size);

    /* 0x31 走队列：队列满时丢最旧（BL616「FIFO full: drop oldest frame」）*/
    if (queue_count(&interrupt_queue) >= 10)
    {
        queue_pop(&interrupt_queue, NULL);
    }
    if (!queue_push(&interrupt_queue,&pkt))
    {
        log_error("bt_hid_interrupt_send queue push failed");
        return;
    }
    stack_handout_credit(1);
}

//*********************************************************************************//
//                               应用生命周期与注册                                   //
//*********************************************************************************//

static int app_state_machine(struct application *app, enum app_state state,
                             struct intent *it) {
    switch (state) {
        case APP_STA_CREATE:
            return bt_init();
        case APP_STA_START:
        case APP_STA_PAUSE:
        case APP_STA_RESUME:
        case APP_STA_STOP:
        case APP_STA_DESTROY:
        case APP_STA_COMPLETE:
            break;
    }

    return 0;
}

static const struct application_operation bt_ops = {
    .state_machine = app_state_machine,
    .event_handler = bt_event_handler,
};

REGISTER_APPLICATION(bt) =
{
    .name = "bt",
    .ops = &bt_ops,
    .state = APP_STA_DESTROY,
};
