//
// 由 awalol 创建于 2026/9/29。
//

#define LOG_TAG             "[DS5_BT]"
#define LOG_ERROR_ENABLE
#define LOG_WARN_ENABLE
#define LOG_INFO_ENABLE
#define LOG_DEBUG_ENABLE
#include "debug.h"
#include "cpu.h"
void ds5_mode_cfg_save(u8 mode);
void ds5_mode_switch_now(u8 mode);

#include "ds5_bt.h"
#include "app_config.h"   /* DS5_INACTIVE_MINUTES */

#include "bt.h"
#include "ibtstack.h"
#include "timer.h"
#include "ds5_report.h"
#include "ds5_state.h"
#include "usb/device/usb_stack.h"
#include "system/includes.h"   /* os_taskq_post_type / Q_CALLBACK */


/* DS5 麦克风 Opus 帧固定长度（与 BL616 参考实现一致） */
#define DS5_MIC_OPUS_SIZE   71
#include "gip_audio.h"
#include "crc.h"

static void usb_deferred_disc_cancel(void);   /* 前向声明：连接时取消延迟断开 */
#include "ds5_usb.h"
#include "ds5_audio.h"

extern u8 ds5_usb_gip_mode;


/* 通知手柄开启/关闭麦克风流：DS5 0x32 扩展输出，pkt[4]=0x03/0x02。
 * 移植自 BL616 audio.c send_mic_status()，CRC 由 bt_hid_interrupt_send 统一填。 */
void ds5_bt_mic_status(int enable)
{
    u8 pkt[142];
    static u8 mic_seq;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x32;
    pkt[1] = (u8)((mic_seq & 0x0F) << 4);
    mic_seq = (mic_seq + 1) & 0x0F;
    pkt[2] = 0x91;          /* audio tag header */
    pkt[3] = 1;
    pkt[4] = enable ? 0x03 : 0x02;
    {
        /* 0x32 也要写 CRC32（seed 0xA2），与 BL616 send_mic_status 一致 */
        uint32_t crc = crc32_seeded(pkt, sizeof(pkt) - 4, 0xA2);
        pkt[sizeof(pkt) - 4] = (u8)(crc & 0xFF);
        pkt[sizeof(pkt) - 3] = (u8)((crc >> 8) & 0xFF);
        pkt[sizeof(pkt) - 2] = (u8)((crc >> 16) & 0xFF);
        pkt[sizeof(pkt) - 1] = (u8)((crc >> 24) & 0xFF);
    }
    bt_hid_interrupt_send(pkt, sizeof(pkt));
    log_info("DS5 mic status -> %d", enable);
}


#ifndef DS5_INACTIVE_MINUTES
#define DS5_INACTIVE_MINUTES   30
#endif

/* ================= 无操作定时断开（对齐 BL616 inactive_time） ================= */
static volatile u32 s_act_ms;        /* 最后一次有效操作的时间 */
static volatile u8  s_audio_active;  /* 音频流活跃（不计时） */
static u8  s_inactive_done;          /* 本轮已触发过，避免重复断开 */

void ds5_inactive_set_audio(u8 on)
{
    s_audio_active = on ? 1 : 0;
    s_act_ms = sys_timer_get_ms();   /* 音频开关瞬间重置计时，避免立刻超时 */
}

/* 与 BL616 has_user_activity() 完全一致（payload 起点 = 摇杆 LX） */
static u8 pl_has_activity(const u8 *p)
{
    u8 lx = p[0], ly = p[1], rx = p[2], ry = p[3];
    u8 l2 = p[4], r2 = p[5];
    u8 b7 = p[7], b8 = p[8], b9 = p[9];

    if (lx < 0x70 || lx > 0x90 || ly < 0x70 || ly > 0x90 ||
        rx < 0x70 || rx > 0x90 || ry < 0x70 || ry > 0x90) {
        return 1;
    }
    if (l2 > 5 || r2 > 5) {
        return 1;
    }
    if ((b7 & 0xF0) || (b7 & 0x0F) != 0x08 || b8 || (b9 & 0x03)) {
        return 1;
    }
    return 0;
}

void ds5_inactive_reset(void)
{
    s_act_ms = sys_timer_get_ms();
    s_inactive_done = 0;
}

void ds5_hid_input_report(const u8* packet, u16 size)
{
    /* 本工程的 BT 层送上来的是带 0xA1 HID 头的完整报告：
     *   packet[0] = 0xA1（HIDP DATA input）
     *   packet[1] = 报告 ID（0x31 = 完整状态/麦克风，0x01 = 简易状态）
     *   packet[2] = seq / flags（bit1=1 表示本包是麦克风 Opus 帧）
     *   packet[3..] = 载荷
     * 只有 0x31 报告才做状态/麦克风处理，0x01 报告直接丢弃（长度不够，越界会误触发按键）。 */
    if (size < 4 || packet[0] != 0xA1 || packet[1] != 0x31) {
        return;
    }

    if ((packet[2] >> 1) & 1) {          /* 麦克风 Opus 帧 */
        /* 与 BL616 一致：DS5 麦克风 Opus 帧固定 71 字节，报告尾部还有若干字节
         * （序列/校验），整段喂给解码器会产生"噪声混人声"。*/
        u16 n = (u16)(size - 4);
        if (n > DS5_MIC_OPUS_SIZE) {
            n = DS5_MIC_OPUS_SIZE;
        }
        /* 每帧都打印会淹掉串口并拖慢 BT 回调，改成 1 秒一条统计 */
        static u32 mic_log_cnt;
        if (++mic_log_cnt >= 100) {
            log_info("MIC frames=%u len=%u", (unsigned)mic_log_cnt, (unsigned)n);
            mic_log_cnt = 0;
        }
        gip_mic_feed(packet + 4, n);
        return;
    }

    /* ---- 控制器模式切换：PS + D-pad（对齐 BL616）----
     *   PS + 右(2) -> GIP（Xbox 兼容）
     *   PS + 左(6) -> DS（DualSense）
     * 存 NV 后重启生效。第一次先打印原始字节，用于确认载荷偏移。 */
    {
        const u8 *pl = packet + 3;          /* 载荷候选起点 */

        /* ---- 无操作定时断开（BL616 同款）---- */
        if (DS5_INACTIVE_MINUTES) {
            u32 now = sys_timer_get_ms();
            if (!s_act_ms) {
                s_act_ms = now;
            }
            if (pl_has_activity(pl)) {
                s_act_ms = now;
                s_inactive_done = 0;
            } else if (!s_inactive_done && !s_audio_active &&
                       (u32)(now - s_act_ms) >= (u32)DS5_INACTIVE_MINUTES * 60000u) {
                s_inactive_done = 1;
                log_info("inactive %u min -> reboot (drop link, controller powers off)",
                         (unsigned)DS5_INACTIVE_MINUTES);
                /* 整机复位：BT 链路随之断开，手柄在自身超时后自行关机。
                 * 若需手柄立即关机，可先发 USER_CTRL_POWER_OFF（清配对路径就是这么做的）；
                 * 自动关机场景保留“直接复位”。*/ 
                cpu_reset();
            }
        }

        u8 ps   = pl[9] & 0x01;
        u8 dpad = pl[7] & 0x0F;
        static u8 last_ps;
        static u32 armed_ms;

        if (ps && !last_ps) {
            log_info("PS held: pl7=0x%02x pl9=0x%02x dpad=%u",
                     (unsigned)pl[7], (unsigned)pl[9], (unsigned)dpad);
        }
        last_ps = ps;

        if (ps && (dpad == 2 || dpad == 6)) {
            u32 now = sys_timer_get_ms();
            if (!armed_ms || (u32)(now - armed_ms) > 1500) {
                armed_ms = now;
                {
                    u8 m = (dpad == 2) ? 1 : 0;
                    /* 热切换：只重枚举 USB，BT 链路不动 → 手柄不断连、不关机 */
                    log_info("PS+dpad -> mode %s (reboot)", (dpad == 2) ? "GIP" : "DS");
                    ds5_mode_switch_now(m);
                }
            }
        }
    }

    (void)packet;
    (void)size;

#ifdef ENBALE_POLLING_RATE_TEST
    static u32 start_ms;
    static u32 packets;
    static bool initialized;
    const u32 log_interval_ms = 1000; // 输出间隔，单位 ms
    u32 now_ms = sys_timer_get_ms();


    if (!initialized)
    {
        initialized = true;
        start_ms = now_ms;
        return; // 首包作为统计窗口起点
    }

    packets++;
    u32 elapsed_ms = now_ms - start_ms;
    if (elapsed_ms >= log_interval_ms)
    {
        u32 rate_x10 = (u32)((u64)packets * 10000U / elapsed_ms);
        log_info("HID Interrupt RX: packets=%u, interval=%u ms, rate=%u.%u Hz",
                 (unsigned int)packets, (unsigned int)elapsed_ms,
                 (unsigned int)(rate_x10 / 10U), (unsigned int)(rate_x10 % 10U));

        // log_debug_hexdump(packet,size);

        start_ms = now_ms;
        packets = 0;
    }
#endif

    /* 耳麦插拔：payload[53] bit0（同 BL616 的 DS5_HEADSET_BYTE）*/
    if (size >= 57) {
        u8 plugged = packet[3 + 53] & 1;
        /* 耳麦插拔只在变化时打印一次，避免刷串口影响音频 */
        static u8 last_plugged = 0xFF;
        if (plugged != last_plugged) {
            last_plugged = plugged;
            log_info("headset bit = %u (byte53=0x%02X)", (unsigned)plugged,
                     (unsigned)packet[3 + 53]);
        }
        ds5_report_set_headset(plugged);
        ds5_audio_set_headset(plugged);   /* 编码器 1ch/2ch 跟随耳麦 */
    }

    if (ds5_usb_gip_mode) {
        /* GIP persona：把 DS5 输入喂给 GIP 编码器（state 从 LX 开始，与 DS5 负载同偏移） */
        gip_set_input(packet + 3, 63);
    } else {
        ds5_report_state_update(packet + 3, 63);
        ds5_usb_input_dirty();       /* 有新输入：允许 HID 上报任务发送 */
    }
}

void ds5_hid_control_data(const u8* packet, u16 size)
{
    /* 在 btstack 任务中执行：接收 ACL 数据期间避免通过串口完整打印数据包。 */

    if (size <= 2) {
        return;
    }

    /* packet[1] 为 report id，具体缓存由 ds5_report.c 统一管理 */
    ds5_report_feature_update(packet[1], (u8 *)(packet + 2), size - 2);

    if (packet[1] == 0x20) {
        if (packet[23] == 0x44) {
            log_info("Connected DSE Controller\n");
        } else {
            printf("Connected DS5 Controller\n");
    ds5_bond_flag_confirm();   /* 已存在可用配对 */
        }
        usb_start(1,0);
    }
}

static SetStateData init_state = {
    .AllowAudioControl = 1,
    .AllowLedColor = 1,
    /* 对齐 BL616 的 state_mgr_apply_config()：连接时把配置默认音量下发一次。
     * 不能省：手柄可能记着旧固件写入的 0，导致"开流无声、动一下滑块才有"。
     * 主机初始的输出帧由 stealth 逻辑吞掉，不会覆盖这里的 100。*/
    .AllowHeadphoneVolume = 1,
    .AllowSpeakerVolume = 1,
    .AllowMicVolume = 0,          /* 麦克风增益仍交还手柄 */
    .VolumeHeadphones = DS5_DEFAULT_SPK_VOL,
    .VolumeSpeaker = DS5_DEFAULT_SPK_VOL,
    .VolumeMic = 48,
    .MicSelect = 0,
    .NoiseCancelEnable = 0,   /* 试验：关闭手柄降噪(部分资料称会影响音频链路) */
    .AllowLightBrightnessChange = 1,
    .AllowColorLightFadeAnimation = 1,
    .LightFadeAnimation = FadeOut,
    .LightBrightness = Bright,
    /* RGB LED：白色，对齐 BL616 的 CFG_DEFAULT_LED_R/G/B = 0xFF/0xFF/0xFF */
    .LedRed = 0xff,
    .LedGreen = 0xff,
    .LedBlue = 0xff,
};

/* 主机开始播放时再发一次 primer：连接时那一次可能早于音频通路就绪，
 * 表现为"开流无声、滑一下音量才有"。*/
void ds5_bt_resend_state(void)
{
    ds5_report_send_state(&init_state);
}

/* 临时诊断：把切换流程的最后一个标记用灯条颜色告诉用户。
 * 1=红 2=绿 3=蓝 4=黄 9=紫（保存失败）；0/其他=白（正常）*/
static void ds5_apply_debug_color(void)
{
    extern u8 ds5_dbg_read(void);
    extern void ds5_dbg_mark(u8 v);
    u8 m = ds5_dbg_read();

    ds5_dbg_mark(0);          /* 只显示一次 */

    switch (m) {
    case 1: init_state.LedRed = 255; init_state.LedGreen = 0;   init_state.LedBlue = 0;   break;
    case 2: init_state.LedRed = 0;   init_state.LedGreen = 255; init_state.LedBlue = 0;   break;
    case 3: init_state.LedRed = 0;   init_state.LedGreen = 0;   init_state.LedBlue = 255; break;
    case 4: init_state.LedRed = 255; init_state.LedGreen = 255; init_state.LedBlue = 0;   break;
    case 9: init_state.LedRed = 255; init_state.LedGreen = 0;   init_state.LedBlue = 255; break;
    default: break;           /* 保持白色 */
    }
}

/* 切换过程的实时状态颜色（走 BT 蓝牙通道，不写 flash）。
 * 用于 release 版：手柄灯条颜色 = 切换走到哪一步。*/
void ds5_bt_diag_color(u8 r, u8 g, u8 b)
{
    init_state.LedRed = r;
    init_state.LedGreen = g;
    init_state.LedBlue = b;
    ds5_report_send_state(&init_state);
}

void ds5_on_connected(void)
{
    usb_deferred_disc_cancel();
    bt_hid_control_get(0x05);
    bt_hid_control_get(0x09);
    bt_hid_control_get(0x20);
    bt_hid_control_get(0x22);
    ds5_apply_debug_color();
    ds5_report_send_state(&init_state);
}

/* 对齐 BL616：手柄断开后不立刻撤 USB，延迟 10s；
 * 期间若重新连上则取消（避免 Windows 反复重新枚举）。*/
#define USB_DEFERRED_DISC_MS  10000
static u16 s_disc_timer_id;

/* usb_pause() 不能在定时器回调里调：音频任务正在写 USB，
 * 拆栈瞬间会访问已释放的寄存器（实测 axi read reserved memory）。
 * 同时 sys_timer_add 是周期定时器，必须自删，否则每 10s 重复拆一次。*/
static void usb_deferred_pause_task(void)
{
    log_info("USB deferred disconnect (no reconnect in 10s)");
    usb_pause(1);
}

static void usb_deferred_disc_cb(void *priv)
{
    (void)priv;

    if (s_disc_timer_id) {
        sys_timer_del(s_disc_timer_id);
        s_disc_timer_id = 0;
    }

    {
        int msg[] = {(int)usb_deferred_pause_task, 0};
        if (os_taskq_post_type("app_core", Q_CALLBACK, 2, msg)) {
            log_error("post deferred usb_pause failed");
        }
    }
}

void ds5_on_disconnected(void)
{
    if (s_disc_timer_id) {
        return;
    }
    s_disc_timer_id = sys_timer_add(NULL, usb_deferred_disc_cb, USB_DEFERRED_DISC_MS);
}

/* 重连时取消延迟断开（由 ds5_on_connected 调用）*/
static void usb_deferred_disc_cancel(void)
{
    if (s_disc_timer_id) {
        sys_timer_del(s_disc_timer_id);
        s_disc_timer_id = 0;
    }
}
