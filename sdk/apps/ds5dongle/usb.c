//
// Created by awalol on 2026/9/28.
//
#include "app_config.h"
#include "syscfg_id.h"
#include "system/includes.h"   /* os_taskq_post_type / Q_CALLBACK */
#include "btstack/avctp_user.h"   /* USER_CTRL_POWER_OFF / bt_emitter_cmd_prepare */

static void gip_speaker_state_send(void);
#include "usb/device/usb_stack.h"
#include "usb/device/custom_hid.h"
#include "ds5_usb.h"

#define LOG_TAG             "[DS5_USB]"
#define LOG_ERROR_ENABLE
#define LOG_WARN_ENABLE
#define LOG_INFO_ENABLE
#define LOG_DEBUG_DISABLE
#include "debug.h"
#include "ds5_audio.h"
#include "ds5_bt.h"
#include "usb/device/uac_audio.h"
#include "app_core.h"
#include "device_event.h"
#include "device/uac_stream.h"
#include "usb.h"
#include "gip_audio.h"
#include "ds5_audio.h"
#include "system/timer.h"
#include "os/os_api.h"

#include "ds5_state.h"
#include "ds5_report.h"
#include "gip.h"


/* 1 = GIP 厂商设备形态（单功能、全速、MS OS 1.0） */
u8 ds5_usb_gip_mode;
/* GIP 状态用：UAC 送入音频管线的 PCM 字节数 */
volatile u32 g_ds5_audio_rx_bytes;
/* USB 是否已经启动：GIP 模式下手柄连接会再次调 usb_start，必须避免重复枚举 */
static u8 ds5_usb_started;

/* USB POWER 初值（0x60=高速，0x40=全速），定义在 apps/common/usb/device/usb_device.c */
extern u32 usb_ds5_power_init;

/* ------------------------- GIP 协议桥接 ------------------------- */
static u16 gip_tick_timer;
static u8 gip_input_task_created;
static u8 gip_poll_task_created;
static int gip_us_timer_id;
static volatile u32 gip_sof_cnt;
static u8 gip_configured;
static u32 gip_start_ms;
static u32 gip_log_ms;
static u32 gip_input_ms;
static u32 gip_in_try, gip_in_ok, gip_in_fail;

static bool gip_send_cb(const uint8_t *pkt, uint16_t len)
{
    if (!custom_hid_get_ready(1)) {
        return false;
    }
    return custom_hid_tx_data(1, pkt, len) != 0;
}

/* GIP 震动输出：主机（Xbox 驱动）会以 3-10ms 的间隔连发 0x09。
 * 每条都直接发一个 78B 的 BT 状态包会把 BT 发送队列打满
 * （实测出现 bt_hid_interrupt_send queue push failed，且 0x39 音频被挤掉）。
 * DualSense 的 ERM 震动不需要这么高的刷新率，这里做“合并 + 限速”：
 *   gip_out_cb 只记录最新值，gip_tick_cb 每 10ms 且值变化时才真正下发。*/
static volatile u8 gip_rumble_l, gip_rumble_r;
static u8 gip_rumble_sent_l = 0xFF, gip_rumble_sent_r = 0xFF;
static u32 gip_rumble_ms;

static void gip_out_cb(const uint8_t *data, uint16_t len)
{
    if (len < 10) {
        return;
    }
    /* [3]=左马达 [4]=右马达 [8]=左扳机 [9]=右扳机（扳机 FFB 后续再做）*/
    gip_rumble_l = data[3];
    gip_rumble_r = data[4];
}

/* 由 gip_tick_cb 调用：限速 25ms，且只在变化时下发（ERM 不需要 100Hz，
 * 否则 78B 状态包会占满 BT 队列，把 0x39 音频挤掉导致扬声器无声）*/
static void gip_rumble_flush(u32 now_ms)
{
    u8 l = gip_rumble_l;
    u8 r = gip_rumble_r;
    SetStateData st;

    if (l == gip_rumble_sent_l && r == gip_rumble_sent_r) {
        return;
    }
    /* 4ms 间隔（≈250Hz）：与 BL616 的主机节奏（XInput 报告率）一致。
     * 2ms 定时器仍负责及时性，这里只限制同一马达值的最短重发间隔。*/
    if (gip_rumble_ms && (u32)(now_ms - gip_rumble_ms) < 4) {
        return;
    }
    gip_rumble_ms = now_ms;
    gip_rumble_sent_l = l;
    gip_rumble_sent_r = r;

    memset(&st, 0, sizeof(st));
    /* 与 BL616 xinput_rumble_to_set_state() 完全一致：
     *   flags0 = HAPTICS_SELECT  -> UseRumbleNotHaptics
     *   flags2 |= ENABLE_IMPROVED_RUMBLE -> EnableImprovedRumbleEmulation
     * 不置 EnableRumbleEmulation（旧仿真：幅度偏大、0-255 变化时重新起振 → 卡顿）。*/
    st.UseRumbleNotHaptics = 1;
    st.EnableImprovedRumbleEmulation = 1;
    st.RumbleEmulationLeft = l;
    st.RumbleEmulationRight = r;
    ds5_report_send_state(&st);
}

/* GIP 输入发送：必须任务上下文调用（中断里发会破坏 ISO OUT 音频）。*/
static void gip_input_send_now(void)
{
    /* 节拍由 2ms 微秒定时器给出（500Hz = GIP 驱动上限），这里不再自行限速。*/
    static u8 last[64];
    static u16 last_n;
    u8 pkt[64];
    u16 n;

    if (!gip_is_ready() || gip_control_pending() || !custom_hid_get_ready(1)) {
        return;
    }
    n = gip_get_input_packet(pkt);
    if (n) {
        memcpy(last, pkt, n);
        last_n = n;
    } else if (last_n) {
        n = last_n;                 /* 无新数据：重复上一帧补足轮询 */
    } else {
        return;
    }
    gip_in_try++;
    if (gip_send_cb(n == last_n && last_n ? last : pkt, n)) {
        gip_in_ok++;
    } else {
        gip_in_fail++;
    }
}

/* GIP 输入上报任务：2ms 一帧 = 500Hz（GIP 驱动上限）。
 * 注意：任务名必须在 app_main.c 的 task_info_table 里登记，否则 task_create 静默失败。*/
#define GIP_INPUT_PERIOD_MS 2

static void __attribute__((unused)) gip_input_task(void *priv)
{
    (void)priv;
    while (1) {
        static u32 last_ms;
        u32 now = sys_timer_get_ms();

        if (!last_ms || (u32)(now - last_ms) >= GIP_INPUT_PERIOD_MS) {
            last_ms = now;
            gip_input_send_now();
        }
        delay_us(500);
    }
}

/* BL616 模型：每收到一帧手柄 BT 输入就发一帧 GIP 输入（端点忙则跳过）。
 * 不使用定时器、不在中断里发送。*/
void ds5_usb_gip_input_kick(void)
{
    /* 已停用：实测在 btstack 回调里发送会让 ISO OUT 音频断流，
     * 与速率无关（10/s 时同样无声）。GIP 输入改由 gip_tick_cb 发送。*/
}

static void gip_sof_handler(struct usb_device_t *usb_device, u32 ep, u32 frame)
{
    (void)usb_device; (void)ep; (void)frame;
    gip_sof_cnt++;
}

static void gip_poll_task(void *priv)
{
    (void)priv;
    while (1) {
        gip_input_send_now();
        delay_us(200);
    }
}

/* 2ms 微秒定时器：500Hz GIP 输入节拍。
 * sys_usec_timer_add(..., call_in_irq=0) 在任务上下文回调，
 * 不在中断、也不在 btstack 回调里发送——这两个上下文都会破坏 ISO 音频。*/
static void gip_us_cb(void *priv)
{
    (void)priv;
    gip_input_send_now();
    /* 震动也在这里下发：2ms 为一格，延迟 <=2ms（等效 BL616 的事件驱动）。
     * 音频已直发 L2CAP，不再与震动抢共用队列，因此可以放心提高频率。*/
    gip_rumble_flush(sys_timer_get_ms());
}

static void gip_tick_cb(void *priv)
{
    u32 now = sys_timer_get_ms();

    (void)priv;

    /* alt1 打开后补发麦克风 ISO IN 首包（此任务上下文写显式缓冲是安全的） */
    gip_audio_prime();

    /* 震动已改到 2ms 微秒定时器里下发（见 gip_us_cb），此处不再处理 */

    /* 不再周期性重发 0x32：每次重发都会被手柄当作"重新开麦"，
     * 导致麦克风 Opus 帧流被反复重置（实测 GIP 下完全收不到帧）。
     * 只在 alt1 打开时由 gip_audio_set_alt() 发一次。*/

    /* 不再依赖 cfg_done：USB 启动 1 秒后直接进入 announce，发送失败由协议层重试 */
    if (!gip_configured && (now - gip_start_ms) > 1000) {
        gip_configured = 1;
        custom_hid_force_ready(1);   /* 厂商类接口没有 SET_IDLE，这里手动放行 */
        gip_on_usb_configured();
        log_info("GIP start announce, hid_ready=%d", custom_hid_get_ready(1));
    }

    if (!gip_log_ms || (now - gip_log_ms) > 2000) {
        gip_log_ms = now;
        log_info("GIP st cfg=%d ready=%d hid=%d ctl=%d in=%u ok=%u fail=%u audio=%u mic=%u micunder=%u sof=%u",
                 gip_configured, gip_is_ready(), custom_hid_get_ready(1),
                 gip_control_pending(), (unsigned)gip_in_try,
                 (unsigned)gip_in_ok, (unsigned)gip_in_fail,
                 (unsigned)g_ds5_audio_rx_bytes, (unsigned)gip_audio_in_pkts(),
                 (unsigned)gip_audio_mic_under(),
                 (unsigned)gip_sof_cnt);
    }

    gip_tick(now);

    /* 对齐 BL616：
     * 1) 音频流开始（收到第一个 ISO OUT 包）时下发一次喇叭/耳机音量状态；
     * 2) 主机音量变化时再下发一次。
     * 不再定时刷，触发点与 BL616 的 usbd_audio_open / usbd_audio_set_volume 对应。*/
    if (gip_is_ready()) {
        static u8 vol_sent, last_vol;
        extern void gip_get_headset_volume(uint8_t *vol, uint8_t *muted);

        if (!vol_sent && g_ds5_audio_rx_bytes) {
            vol_sent = 1;
            gip_speaker_state_send();
        }
        {
            uint8_t hv = 0, hm = 0;
            gip_get_headset_volume(&hv, &hm);
            if (vol_sent && hv != last_vol) {
                extern void ds5_state_set_vol_from_uac(int raw);
                last_vol = hv;
                /* 应用主机音量（0-100），该函数内部会下发状态给手柄 */
                ds5_state_set_vol_from_uac((int)hv);
            }
        }
    }

    /* GIP 输入流：协议层只负责编码，发包由调用方做（125Hz，与 XInput 一致） */
    if (gip_is_ready() && !gip_control_pending() && (now - gip_input_ms) >= 10) {
        u8 pkt[64];
        u16 n;

        gip_input_ms = now;
        n = gip_get_input_packet(pkt);
        if (n) {
            gip_in_try++;
            if (gip_send_cb(pkt, n)) {
                gip_in_ok++;
            } else {
                gip_in_fail++;
            }
        }
    }
}


static void custom_hid_tx_handler(const usb_dev usb_id)
{
    ds5_usb_tx_done();
}

static void custom_hid_rx_handler(const usb_dev usb_id, void *priv, u8 *buf, u32 len)
{
    log_debug("custom_hid_rx_handler >");
    log_debug_hexdump(buf,len);

    if (ds5_usb_gip_mode) {
        gip_on_out(buf, len);
        return;
    }

    ds5_usb_interrupt(buf, len);
}

static void custom_hid_get_report_handler(const usb_dev usb_id, void *priv, u8 *buf, u32 len) {
    log_debug("custom_hid_get_report_handler reply >");
    log_debug_hexdump(buf,len);

    ds5_usb_get_report(buf, len);
}

static void custom_hid_set_report_handler(const usb_dev usb_id, void *priv, u8 *buf, u32 len) {
    log_debug("custom_hid_set_report_handler >");
    log_debug_hexdump(buf,len);

    ds5_usb_set_report(buf, len);
}

static void uac_speaker_rx_handler(void *priv, void *data, int size)
{
    extern volatile u32 g_ds5_audio_rx_bytes;
    g_ds5_audio_rx_bytes += size;
    ds5_audio_rx(data,size);
}

/* GIP ISO 音频：48kHz 立体声扩成 4 通道（ch2/ch3 触觉置 0），与 BL616 usb_audio_feed_stereo48 一致 */
void gip_audio_pcm_out(const s16 *lr, u32 frames)
{
    s16 buf[48 * 4];
    u32 i;

    if (frames > 48) {
        frames = 48;
    }
    for (i = 0; i < frames; i++) {
        buf[i * 4 + 0] = lr[i * 2 + 0];
        buf[i * 4 + 1] = lr[i * 2 + 1];
        buf[i * 4 + 2] = 0;
        buf[i * 4 + 3] = 0;
    }
    g_ds5_audio_rx_bytes += frames * 8;
    ds5_audio_rx((u8 *)buf, frames * 8);
}

/* 主机下发的麦克风增益（Q8，256 = 1.0）。DS 模式下 UAC 的 SET_CUR 音量
 * 需要设备侧应用；GIP 模式由微软驱动在主机侧处理，不需要这里。*/
static volatile s16 s_mic_gain = 256;
static volatile u32 s_mic_peak;     /* 本秒内的麦克风峰值（诊断）*/
static u32 s_mic_peak_ms;

static int uac_mic_tx_handler(void *priv, void *data, int size)
{
    /* UAC1 麦克风：48kHz / 16bit / 2ch，每毫秒 48 帧 = 192 字节。
     * 数据源是手柄 BT 推来的 Opus 帧解码出的 48kHz 单声道 PCM ring，
     * 这里取同样的 48k 采样（decim=1）复制到左右声道。 */
    s16 *out = (s16 *)data;
    s16 mono[96];
    u32 frames = (u32)size / 4;         /* 每帧 2ch * 2B */
    u32 i, got;

    if (!out || !size) {
        return 0;
    }
    if (frames > 96) {
        frames = 96;
    }
    got = gip_mic_take_48k(mono, frames);
    for (i = 0; i < frames; i++) {
        s16 v = (i < got) ? mono[i] : 0;
        s32 g = ((s32)v * s_mic_gain) >> 8;      /* 主机音量滑条 */
        if (g > 32767) {
            g = 32767;
        } else if (g < -32768) {
            g = -32768;
        }
        v = (s16)g;
        out[i * 2 + 0] = v;
        out[i * 2 + 1] = v;
        {
            u32 a = (v < 0) ? (u32)(-v) : (u32)v;
            if (a > s_mic_peak) {
                s_mic_peak = a;
            }
        }
    }
    if (frames * 4 < (u32)size) {
        memset((u8 *)data + frames * 4, 0, (u32)size - frames * 4);
    }

    /* 诊断：每秒打印一次麦克风峰值与当前增益，滑条变化可直接在日志核对 */
    {
        u32 now = sys_timer_get_ms();
        if (!s_mic_peak_ms || (u32)(now - s_mic_peak_ms) >= 1000) {
            log_info("MIC level peak=%u gain=%d", (unsigned)s_mic_peak, (int)s_mic_gain);
            s_mic_peak_ms = now;
            s_mic_peak = 0;
        }
    }
    return size;
}

/**
 * @brief      usb 进入从机模式
 * @param:     usbfd: usb 端口号 0: FUSB端口  1:HUSB端口
 * @param:     class: 从机类指定
 *             0:表示用板级头文件的usb设备类宏定义
 *             1:表示指定usb设备类宏定义
 * @return:    none
 **/
/* ---- 控制器模式持久化（对齐 BL616：存 NV，重启生效） ---- */
#ifndef DS5_MODE_CFG_ID
#define DS5_MODE_CFG_ID   CFG_USER_DEFINE_BEGIN
#endif
#define DS5_MODE_DS     0
#define DS5_MODE_GIP    1

/* NV 记录：4 字节 magic + mode + 校验字。
 * 原来只存 1 字节模式，且「读失败」被当成 DS，导致：
 *   1) 切到 DS 时写失败也被校验当成“成功”；
 *   2) 已是目标模式的判断误判（GIP→DS 直接 return）。*/
struct ds5_mode_rec {
    u8 m0;
    u8 m1;
    u8 mode;
    u8 chk;
};

#define DS5_MODE_REC_M0  'D'
#define DS5_MODE_REC_M1  '5'

static u8 ds5_mode_rec_make(struct ds5_mode_rec *r, u8 mode)
{
    r->m0 = DS5_MODE_REC_M0;
    r->m1 = DS5_MODE_REC_M1;
    r->mode = (mode == DS5_MODE_GIP) ? DS5_MODE_GIP : DS5_MODE_DS;
    r->chk = (u8)(r->m0 ^ r->m1 ^ r->mode ^ 0xA5);
    return 0;
}

/* 返回 0 = 无效/NV 里没有或校验不过 */
static u8 ds5_mode_rec_read(struct ds5_mode_rec *r)
{
    struct ds5_mode_rec t;

    if (syscfg_read(DS5_MODE_CFG_ID, &t, sizeof(t)) != sizeof(t)) {
        return 0;
    }
    if (t.m0 != DS5_MODE_REC_M0 || t.m1 != DS5_MODE_REC_M1) {
        return 0;
    }
    if (t.chk != (u8)(t.m0 ^ t.m1 ^ t.mode ^ 0xA5)) {
        return 0;
    }
    if (t.mode != DS5_MODE_DS && t.mode != DS5_MODE_GIP) {
        return 0;
    }
    *r = t;
    return 1;
}

/* 切换流程追踪：每走一步写一个小标记，重启后用手柄灯条颜色显示。
 * release 版没有串口日志，这是唯一能看到“卡在哪一步”的手段。
 * 1=进入保存 2=保存完成 3=关机报告已发 4=链路已断 */
#define DS5_DBG_CFG_ID   (CFG_USER_DEFINE_BEGIN + 7)

#include "asm/power/p33/p33_sfr.h"

/* ===== 跨复位传递目标模式（RTC 域寄存器） =====
 * 实测：GIP 档下不管怎么静默外设，一写 flash（NV）就把系统卡死。
 * 所以切模式**不写 flash**：目标模式写进 RTC 数据寄存器（软复位保留），
 * 开机时再在干净上下文（USB/GIP 都没起）里落到 NV。*/
#define DS5_RTC_DAT0    R3_RTC_DAT0
#define DS5_RTC_DAT1    R3_RTC_DAT1
#define DS5_RTC_DAT2    R3_RTC_DAT2
#define DS5_RTC_DAT3    R3_RTC_DAT3

static void ds5_mode_ret_write(u8 mode)
{
    u8 m0 = 0x5A;
    u8 m1 = 0xA5;
    u8 chk = (u8)(m0 ^ m1 ^ mode ^ 0x3C);

    p33_tx_1byte(DS5_RTC_DAT0, m0);
    p33_tx_1byte(DS5_RTC_DAT1, m1);
    p33_tx_1byte(DS5_RTC_DAT2, (mode == DS5_MODE_GIP) ? DS5_MODE_GIP : DS5_MODE_DS);
    p33_tx_1byte(DS5_RTC_DAT3, chk);
}

static u8 ds5_mode_ret_read(u8 *mode)
{
    u8 m0 = p33_rx_1byte(DS5_RTC_DAT0);
    u8 m1 = p33_rx_1byte(DS5_RTC_DAT1);
    u8 v  = p33_rx_1byte(DS5_RTC_DAT2);
    u8 c  = p33_rx_1byte(DS5_RTC_DAT3);

    if (m0 != 0x5A || m1 != 0xA5) {
        return 0;
    }
    if (c != (u8)(m0 ^ m1 ^ v ^ 0x3C)) {
        return 0;
    }
    if (v != DS5_MODE_DS && v != DS5_MODE_GIP) {
        return 0;
    }
    *mode = v;
    return 1;
}

static void ds5_mode_ret_clear(void)
{
    p33_tx_1byte(DS5_RTC_DAT0, 0);
}

void ds5_dbg_mark(u8 v)
{
    syscfg_write(DS5_DBG_CFG_ID, &v, 1);
}

u8 ds5_dbg_read(void)
{
    u8 v = 0;
    if (syscfg_read(DS5_DBG_CFG_ID, &v, 1) != 1) {
        return 0;
    }
    return v;
}

u8 ds5_mode_cfg_valid(void)
{
    struct ds5_mode_rec r;
    return ds5_mode_rec_read(&r);
}

u8 ds5_mode_cfg_load(void)
{
    struct ds5_mode_rec r;

    if (!ds5_mode_rec_read(&r)) {
        return DS5_MODE_DS;         /* 没有有效记录：默认 DS */
    }
    return (r.mode == DS5_MODE_GIP) ? DS5_MODE_GIP : DS5_MODE_DS;
}

u8 ds5_mode_cfg_save_verified(u8 mode)
{
    struct ds5_mode_rec w, r;
    int i;

    ds5_mode_rec_make(&w, mode);

    /* 注意：不能写完立刻读回就当成功——VM 可能还在缓存/整理中。
     * 实测过“校验通过但重启后读到旧值”（目标模式丢失）。
     * 因此：写 → 等 500ms → 再校验；不对就重写一次。*/
    for (i = 0; i < 2; i++) {
        if (syscfg_write(DS5_MODE_CFG_ID, &w, sizeof(w)) != sizeof(w)) {
            log_error("mode cfg write ret %d", i);
        }
        delay_ms(500);
        if (ds5_mode_rec_read(&r) && r.mode == w.mode) {
            return 0;
        }
        log_error("mode cfg verify failed (try %d)", i);
    }
    return 1;
}

/* GIP 模式下手柄内置喇叭默认未使能（只有插耳机才有声）。
 * 用 DS 模式同一套状态下发 AllowSpeakerVolume / VolumeSpeaker；
 * 单次下发可能因手柄 HID 通道尚未就绪被丢弃，因此由 gip_tick_cb 周期重发。*/
static void gip_speaker_state_send(void)
{
    extern void ds5_state_copy_volume_state(u8 *buf, u8 len);
    extern int ds5_report_send_state_raw(u8 *buf, u8 len);
    u8 vbuf[63];

    ds5_state_copy_volume_state(vbuf, sizeof(vbuf));
    ds5_report_send_state_raw(vbuf, sizeof(vbuf));
}

/* 模式切换：**先让手柄关机（立刻断链），再整机重启**。
 *
 * 为什么用 POWER_OFF：杰理 emitter 接口里只有它能真正踢掉链路
 * （USER_CTRL_DISCONNECTION_HCI / USER_CTRL_DETACH / lmp_hci_disconnect 均无效），
 * 双击电源键清配对就是用它，已验证。
 *
 * 为什么重启：运行中重枚举 USB（热切换）在 release 版会失败，
 * 这套杰理 USB 栈不支持运行中拆/建设备。重启后是冷启动枚举，不存在这个问题。
 * 与 BL616 一致（它也是存 NV 后整机重启）。
 *
 * 重启后：NV 里已是新模式；bond 保留；用户按 PS 开机，
 * 手柄 page 回来即可（不需 PS+Create）。*/
static volatile u8 s_mode_switch_req;      /* 请求标志 */
static volatile u8 s_mode_switch_target;   /* 目标模式 */

/* 独立任务轮询请求，不依赖 os_taskq投递。
 * 实测：release 版在 GIP 负载下「post 到 app_core」会失败，
 * 导致 GIP→DS 一直切不成（debug 版因日志延迟偶然成功）。*/
static void gip_stop_timers(void);

static void btstack_post(void (*callback)(void))
{
    int msg[] = {(int)callback, 0};
    int err = os_taskq_post_type("btstack", Q_CALLBACK, ARRAY_SIZE(msg), msg);
    if (err) {
        printf("UART command queue failed: %d\n", err);
    }
}

static void ds5_mode_switch_task(void *priv)
{
    (void)priv;

    while (1) {
        u8 mode;

        if (!s_mode_switch_req) {
            os_time_dly(1);          /* 10ms */
            continue;
        }

        mode = s_mode_switch_target;
        s_mode_switch_req = 0;

        /* ① 先把 GIP 的活动停掉（定时器 + ISO 音频）。
         * 实测：GIP 档下直接写 NV（flash）会把系统卡住（LED 常亮）、
         * 连追踪标记都写不进去；先停掉 ISO/定时器后再写就正常。*/
        extern void ds5_bt_diag_color(u8 r, u8 g, u8 b);

        ds5_bt_diag_color(255, 0, 0);        /* 红：进入切换 */
        gip_stop_timers();
        gip_audio_force_close();
        ds5_bt_diag_color(0, 255, 0);        /* 绿：GIP 已静默 */
        delay_ms(30);

        /* GIP 档下直接写 flash 会把系统卡死；先把 USB（含 ISO 音频）停掉。 */
        usb_pause(1);
        ds5_bt_diag_color(0, 0, 255);        /* 蓝：USB 已停 */
        delay_ms(100);

        /* ② 写 NV（带读回校验）；失败就不重启，保持旧模式 */
        /* 不写 flash（GIP 档写 flash 必卡死）：目标模式只写 RTC 域寄存器 */
        ds5_mode_ret_write(mode);
        ds5_bt_diag_color(255, 255, 0);      /* 黄：目标模式已记录 */
        delay_ms(300);               /* 等 Flash 落盘 */

        /* ② 给手柄发关机特性报告（对齐 BL616 usb_wake.c）。
         * 报告是入队后由协议栈发出：若没真正发出去，手柄会在丢链后
         * 5s 才自己关机。所以「发一次 → 等链路断 → 没断就重发」。*/
        {
            extern u8 ds5_bt_power_off_controller(void);
            extern void ds5_bt_power_off(void);
            extern void ds5_system_reset(void);
            extern u8 ds5_bt_link_up(void);
            int try;

            for (try = 0; try < 3; try++) {
                btstack_post(ds5_system_reset);
                /*if (ds5_bt_power_off_controller() == 0) {
                    log_info("mode switch: HID power-off report sent (%d)", try);
                    ds5_dbg_mark(3);
                } else {
                    log_error("mode switch: control channel not ready");
                }*/
                /* 等 400ms：手柄收到关机命令会很快断链 */
                {
                    int i;
                    for (i = 0; i < 20; i++) {
                        if (!ds5_bt_link_up()) {
                            break;
                        }
                        delay_ms(20);
                    }
                }
                if (!ds5_bt_link_up()) {
                    log_info("mode switch: link down");
                    ds5_dbg_mark(4);
                    break;
                }
            }
            if (ds5_bt_link_up()) {
                log_error("mode switch: link still up after retries");
            }
        }

        delay_ms(300);               /* 协议栈收尾 */
        log_info("mode switch: reboot into new persona");
        cpu_reset();
    }
}

static void gip_stop_timers(void)
{
    if (gip_tick_timer) {
        sys_timer_del(gip_tick_timer);
        gip_tick_timer = 0;
    }
    if (gip_us_timer_id) {
        sys_usec_timer_del(gip_us_timer_id);
        gip_us_timer_id = 0;
    }
}

/* 开机时调用（app_main 最早期）：若 RTC 里有目标模式，
 * 在此时（USB/GIP/音频都还没起）安全地写回 NV，保证下次上电也是新模式。*/
void ds5_mode_boot_apply(void)
{
    u8 mode;

    if (!ds5_mode_ret_read(&mode)) {
        return;
    }
    ds5_mode_ret_clear();

    if (ds5_mode_cfg_save_verified(mode) == 0) {
        log_info("mode boot apply: %s (from RTC)", (mode == DS5_MODE_GIP) ? "GIP" : "DS");
    } else {
        log_error("mode boot apply: NV write failed");
    }
}

void ds5_mode_switch_start(void)
{
    /* 栈不能太小：这个任务里要跑 flash 写、log 变参、HID 包构造。
     * 1KB 时在 release/GIP 负载下曾出现异常复位（手柄 5s 后才关机、模式没变）。*/
    os_task_create(ds5_mode_switch_task, NULL, 9, 4096, 0, "mode_switch");
}

/* 模式切换请求（BT 回调里只置标志）。
 * 「已是目标模式」用**当前 USB persona**判断，不用 NV：
 * NV 一旦被上次失败污染成目标值，用 NV 判断会永远 return。*/
void ds5_mode_switch_now(u8 mode)
{
    u8 want_gip = (mode == DS5_MODE_GIP) ? 1 : 0;

    if (s_mode_switch_req) {
        return;
    }
    if ((u8)(ds5_usb_gip_mode ? 1 : 0) == want_gip) {
        log_info("mode switch: already %s, ignore", want_gip ? "GIP" : "DS");
        return;
    }

    s_mode_switch_target = mode;
    s_mode_switch_req = 1;
    log_info("PS+dpad -> mode %s: request", want_gip ? "GIP" : "DS");
}

void usb_start(const usb_dev usbfd, u32 class)
{
    log_info("usb_start");
#if DS5_GIP_PROBE
    ds5_usb_gip_mode = 1;
#endif
    /* NV 里的选择优先（PS+D-pad 组合键写入） */
    {
        u8 m = ds5_mode_cfg_load();
        ds5_usb_gip_mode = (m == DS5_MODE_GIP);
        log_info("controller mode = %s (nv)", ds5_usb_gip_mode ? "GIP" : "DS");
    }
    {
        static u8 switch_task_created;
        if (!switch_task_created) {
            switch_task_created = 1;
            ds5_mode_switch_start();
        }
    }

    if (ds5_usb_started) {
        /* 手柄连接/重连时 ds5_bt 会再调一次；USB 会话已经在跑，不能再枚举一次
         * （重复 usb_device_mode 会导致 USB 栈内部除零复位）*/
        log_info("usb_start skipped: usb session already running");
        return;
    }
    ds5_usb_started = 1;
#if DS5_FORCE_FS
    /* 统一全速：DS 也走 FS，模式切换无需重协商速度 */
    usb_ds5_power_init = 0x40;
    log_info("DS5_FORCE_FS=1: DS persona forced to FULL SPEED");
#endif
    if (ds5_usb_gip_mode) {
        /* GIP：厂商接口（中断 + 独立接口的 ISO 音频），必须全速 */
        usb_ds5_power_init = 0x40;
        class = CUSTOM_HID_CLASS;
        log_info("GIP mode: vendor gip + iso audio, full speed");
        gip_init(gip_send_cb, gip_out_cb);
        gip_speaker_state_send();
        gip_on_usb_reset();
        gip_configured = 0;
        gip_start_ms = sys_timer_get_ms();
        gip_log_ms = 0;
        gip_input_ms = 0;
        if (!gip_tick_timer) {
            /* 注意：不要在这里起“delay_us 轮询发送任务”。
         * 实测 delay_us() 会长时间关中断，直接把 ISO OUT 音频拖死（手柄无声），
         * 而 GIP 输入速率本来也被主机轮询限制在 ~110/s，收益为负。
         * 输入上报继续由 gip_tick_cb（sys_timer，10ms=100Hz）驱动。*/
        gip_tick_timer = sys_timer_add(NULL, gip_tick_cb, 1);
        if (!gip_us_timer_id) {
            gip_us_timer_id = sys_usec_timer_add(NULL, gip_us_cb, 2000, 0, 0);
            log_info("GIP input usec timer %d (2ms/500Hz)", gip_us_timer_id);
        }   /* 1ms 轮询，对齐 BL616 GIP */
        }
    } else if (class == 0) {
        class = USB_DEVICE_CLASS_CONFIG_2_0;
    }

    usb_device_mode(usbfd, class);
    /* 先注册麦克风发送回调：麦克风流打开前 uac_mic_stream_read() 会因回调为空
     * 打印 'N' 并送静音，注册放在这里可以避免窗口期 */
    set_uac_mic_tx_handler(usbfd, NULL, uac_mic_tx_handler);
    custom_hid_set_rx_hook(usbfd, NULL, custom_hid_rx_handler);
    custom_hid_set_get_report_hook(usbfd, NULL, custom_hid_get_report_handler);
    custom_hid_set_set_report_hook(usbfd, NULL, custom_hid_set_report_handler);

    if (!ds5_usb_gip_mode) {
        ds5_usb_init();
        ds5_usb_stealth_reset();   /* 枚举后先吞掉主机的前几个初始输出帧 */
        /* 回报率节拍用 SOF：先挂到 HID IN 端点槽位，再开启 SOF 中断
         * （只调 usb_g_set_sof_hander 不会触发，必须 usb_sof_isr_reg 打开中断）*/
        usb_g_set_sof_hander(usbfd, CUSTOM_HID_EP_IN | USB_DIR_IN, ds5_usb_sof_handler);
        usb_sof_isr_reg(usbfd, 3, 0);
    }
    custom_hid_set_tx_hook(usbfd, custom_hid_tx_handler);
    /* GIP 模式音频走厂商 ISO（接口 1），不经 UAC */
    ds5_audio_init();

}

void usb_pause(const usb_dev usb_id)
{
    log_info("usb_pause");

    ds5_usb_started = 0;
    usb_device_mode(usb_id,0);

    /* usb_device_mode(id,0) 是异步生效的：实测调用后 SOF 还会再进 0.7 s。
     * 在此等 SOF 计数停止变化（最多 300 ms），
     * 避免“刚停就重建”导致的竞态。*/
    {
        extern u32 ds5_usb_sof_count(void);
        u32 last = ds5_usb_sof_count();
        u32 quiet_ms = 0;
        u32 waited = 0;

        while (quiet_ms < 20 && waited < 300) {
            delay_ms(2);
            waited += 2;
            if (ds5_usb_sof_count() == last) {
                quiet_ms += 2;
            } else {
                last = ds5_usb_sof_count();
                quiet_ms = 0;
            }
        }
    }
}

void usb_init() {
}

/* SDK 的 UAC 静音弱回调：主机静音时同步给手柄 */
void uac_mute_event_cb(u8 usb_id, u8 mute)
{
    (void)usb_id;
    log_info("UAC mute=%d", mute);
    ds5_state_set_mute(mute);
}

int usb_audio_event_handler(void *evt)
{
    struct device_event *event = evt;
    int usb_id = (int)event->arg;
    int value = event->value;

    switch (event->event)
    {
    case USB_AUDIO_PLAY_OPEN:
        ds5_inactive_set_audio(1);
        log_info("USB_AUDIO_PLAY_OPEN");
        set_uac_speaker_rx_handler(usb_id, NULL, uac_speaker_rx_handler);
        ds5_audio_play_open();     /* 复位 Opus 编码器与累加器 */
        ds5_bt_resend_state();     /* 再发一次 primer：确保默认音量在通路就绪后生效 */
        break;
    case USB_AUDIO_PLAY_CLOSE:
        ds5_inactive_set_audio(0);
        log_info("USB_AUDIO_PLAY_CLOSE");
        ds5_audio_speaker_closed();     /* 补静音尾巴帧，避免手柄残留最后一段 */
        break;
    case USB_AUDIO_MIC_OPEN:
        log_info("USB_AUDIO_MIC_OPEN");
        set_uac_mic_tx_handler(usb_id,NULL,uac_mic_tx_handler);
        gip_mic_reset();            /* 复位解码器，避免上一轮流残留 */
        ds5_report_set_mic_enabled(1);   /* 0x39 头告知手柄：麦克风开 */
        ds5_bt_mic_status(1);       /* 让手柄开始推送麦克风 Opus 帧 */
        break;
    case USB_AUDIO_MIC_CLOSE:
        /* 对齐 BL616 的 usbd_audio_close()：关闭时把麦克风发送回调卸掉，
         * 让 SDK 真正停止轮询 mic IN 端点，释放 USB 带宽（否则 HID 轮询回不到高位）。
         * 回调会在下次 MIC_OPEN 时重新注册。*/
        set_uac_mic_tx_handler(usb_id, NULL, NULL);
        gip_mic_reset();
        ds5_report_set_mic_enabled(0);   /* 0x39 头告知手柄：麦克风关 */
        /* BL616 的做法：下发 0x32 麦克风状态(off)，让手柄停止推送麦克风 Opus 帧。
         * 否则 BT 上行带宽一直被麦克风占用，控制器只能以较低速率上报输入
         * （表现为“有效回报率”掉到 600 且关麦后不恢复）。*/
        ds5_bt_mic_status(0);
        break;
    case USB_AUDIO_SET_MIC_VOL: {
        /* 主机下发的麦克风音量：多数主机给百分比(0~100)，
         * 也可能是 1/256dB 定点。超过 100 时按"未变化"处理，避免误放大。*/
        int v = (int)((u32)value & 0xffff);
        if (v <= 100) {
            s_mic_gain = (s16)((v * 256) / 100);
            log_info("USB_AUDIO_SET_MIC_VOL : %d%% -> gain %d", v, (int)s_mic_gain);
        } else {
            log_info("USB_AUDIO_SET_MIC_VOL : raw %d (ignored)", v);
        }
        break;
    }
    case USB_AUDIO_SET_PLAY_VOL:
            int l = (int)((u32)value & 0xffff);
            int r = (int)(((u32)value >> 16) & 0xffff);
            log_debug("USB_AUDIO_SET_PLAY%d_VOL : %d %d", usb_id, l, r);
            ds5_state_set_vol_from_uac(l);   /* 主机音量：自适应 百分比 / 1-256dB */
            break;
    default:
        log_info("%s> %d", __func__, event->event);
        break;
    }

    return FALSE;
}

