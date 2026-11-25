//
// Created by awalol on 2026/9/28.
//
#include "app_config.h"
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
#include "usb/device/uac_audio.h"
#include "app_core.h"
#include "device_event.h"
#include "device/uac_stream.h"
#include "usb.h"
#include "system/timer.h"
#include "os/os_api.h"

#include "ds5_state.h"
#include "ds5_report.h"
#include "gip.h"

static void fs_cmd_timer_start(void);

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

static void gip_out_cb(const uint8_t *data, uint16_t len)
{
    /* GIP 震动输出（xin[10]）：[3]=左马达 [4]=右马达 [8]=左扳机 [9]=右扳机
     * 先映射到 DualSense 的两个 ERM 马达，扳机 FFB 后续再做。 */
    SetStateData st;

    if (len < 10) {
        return;
    }
    memset(&st, 0, sizeof(st));
    st.EnableRumbleEmulation = 1;
    st.UseRumbleNotHaptics = 1;
    st.RumbleEmulationLeft = data[3];
    st.RumbleEmulationRight = data[4];
    ds5_report_send_state(&st);
    log_info("GIP rumble L=%u R=%u LT=%u RT=%u",
             data[3], data[4], data[8], data[9]);
}

static void gip_tick_cb(void *priv)
{
    u32 now = sys_timer_get_ms();

    (void)priv;

    /* 不再依赖 cfg_done：USB 启动 1 秒后直接进入 announce，发送失败由协议层重试 */
    if (!gip_configured && (now - gip_start_ms) > 1000) {
        gip_configured = 1;
        custom_hid_force_ready(1);   /* 厂商类接口没有 SET_IDLE，这里手动放行 */
        gip_on_usb_configured();
        log_info("GIP start announce, hid_ready=%d", custom_hid_get_ready(1));
    }

    if (!gip_log_ms || (now - gip_log_ms) > 2000) {
        gip_log_ms = now;
        log_info("GIP st cfg=%d ready=%d hid=%d ctl=%d in=%u ok=%u fail=%u audio=%u",
                 gip_configured, gip_is_ready(), custom_hid_get_ready(1),
                 gip_control_pending(), (unsigned)gip_in_try,
                 (unsigned)gip_in_ok, (unsigned)gip_in_fail,
                 (unsigned)g_ds5_audio_rx_bytes);
    }

    gip_tick(now);

    /* GIP 输入流：协议层只负责编码，发包由调用方做（125Hz，与 XInput 一致） */
    if (gip_is_ready() && !gip_control_pending() && (now - gip_input_ms) >= 8) {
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

static int uac_mic_tx_handler(void *priv, void *data, int size) {
    memset(data,0,size);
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
void usb_start(const usb_dev usbfd, u32 class)
{
    log_info("usb_start");
#if DS5_GIP_PROBE
    ds5_usb_gip_mode = 1;
#endif
    if (ds5_usb_gip_mode && ds5_usb_started) {
        /* 手柄连接/重连时 ds5_bt 会再调一次；GIP 会话已经在跑，不能再枚举一次 */
        log_info("usb_start skipped: GIP session already running");
        return;
    }
    ds5_usb_started = 1;
    if (ds5_usb_gip_mode) {
        /* GIP：厂商接口（中断 + 独立接口的 ISO 音频），必须全速 */
        usb_ds5_power_init = 0x40;
        class = CUSTOM_HID_CLASS;
        log_info("GIP mode: vendor gip + iso audio, full speed");
        gip_init(gip_send_cb, gip_out_cb);
        gip_on_usb_reset();
        gip_configured = 0;
        gip_start_ms = sys_timer_get_ms();
        gip_log_ms = 0;
        gip_input_ms = 0;
        if (!gip_tick_timer) {
            gip_tick_timer = sys_timer_add(NULL, gip_tick_cb, 5);
        }
    } else if (class == 0) {
        class = USB_DEVICE_CLASS_CONFIG_2_0;
    }

    usb_device_mode(usbfd, class);
    custom_hid_set_rx_hook(usbfd, NULL, custom_hid_rx_handler);
    custom_hid_set_get_report_hook(usbfd, NULL, custom_hid_get_report_handler);
    custom_hid_set_set_report_hook(usbfd, NULL, custom_hid_set_report_handler);

    if (!ds5_usb_gip_mode) {
        ds5_usb_init();
    }
    custom_hid_set_tx_hook(usbfd, custom_hid_tx_handler);
    /* GIP 模式音频走厂商 ISO（接口 1），不经 UAC */
    ds5_audio_init();
    fs_cmd_timer_start();
}

void usb_pause(const usb_dev usb_id)
{
    log_info("usb_pause");

    ds5_usb_started = 0;
    usb_device_mode(usb_id,0);
}

void usb_init() {
}

int usb_audio_event_handler(void *evt)
{
    struct device_event *event = evt;
    int usb_id = (int)event->arg;
    int value = event->value;

    switch (event->event)
    {
    case USB_AUDIO_PLAY_OPEN:
        log_info("USB_AUDIO_PLAY_OPEN");
        set_uac_speaker_rx_handler(usb_id, NULL, uac_speaker_rx_handler);
        break;
    case USB_AUDIO_MIC_OPEN:
        log_info("USB_AUDIO_MIC_OPEN");
        set_uac_mic_tx_handler(usb_id,NULL,uac_mic_tx_handler);
        break;
    case USB_AUDIO_SET_PLAY_VOL:
            int l = (int)((u32)value & 0xffff);
            int r = (int)(((u32)value >> 16) & 0xffff);
            log_debug("USB_AUDIO_SET_PLAY%d_VOL : %d %d", usb_id, l, r);
            ds5_state_set_vol(l,255);
            break;
    default:
        log_info("%s> %d", __func__, event->event);
        break;
    }

    return FALSE;
}

/* ============================================================================
 * 调试探针：在 HUSB 上运行时切换到全速（GIP persona 需要）
 *
 *   mode 0 = 高速（0x60，清 DEVCTL bit1）
 *   mode 1 = 全速（0x40，清 DEVCTL bit1）
 *   mode 2 = 全速（0x40）+ DEVCTL bit1
 *   mode 3 = 高速（0x60）+ DEVCTL bit1
 *
 * 重新初始化后每秒打印一次 bSpeed / POWER / DEVCTL，确认链路速度后删除本段。
 * ==========================================================================*/
extern u32 usb_ds5_power_init;   /* 定义在 apps/common/usb/device/usb_device.c */

static u16 fs_probe_timer;
static u32 fs_probe_mode = 0;

/* SOF 中断计数：全速 ~1000/s，高速 ~8000/s，用来无串口判定链路速度 */
u32 ds5_probe_sof_hz;
static volatile u32 fs_sof_cnt;

static void fs_sof_cb(struct usb_device_t *dev, u32 ep, u32 frame)
{
    (void)dev; (void)ep; (void)frame;
    fs_sof_cnt++;
}

static void fs_probe_report(const char *tag)
{
    struct usb_device_t *dev = usb_id2device(1);

    log_info("FS_PROBE %s mode=%u bSpeed=%u (1=FULL 2=HIGH) POWER=0x%02x DEVCTL=0x%02x",
           tag, (unsigned)fs_probe_mode,
           dev ? (unsigned)dev->bSpeed : 0xff,
           (unsigned)(usb_read_power(1) & 0xff),
           (unsigned)(usb_read_devctl(1) & 0xff));
}

static void fs_probe_tick(void *priv)
{
    (void)priv;
    ds5_probe_sof_hz = fs_sof_cnt;
    fs_sof_cnt = 0;
    fs_probe_report("tick");
}

void ds5_usb_fs_report(void)
{
    fs_probe_report("query");
}

/* USB HID OUT 调试命令：ISR 里只置标志，实际切换放到 sys_timer 任务里做 */
static volatile u8 fs_cmd_pending;
static u16 fs_cmd_timer;

static void fs_cmd_tick(void *priv)
{
    u8 c = fs_cmd_pending;

    (void)priv;
    if (!c) {
        return;
    }
    fs_cmd_pending = 0;
    log_info("USB CMD '%c'", c);
    switch (c) {
    case 'F': ds5_usb_fs_probe(1); break;
    case 'G': ds5_usb_fs_probe(0); break;
    case 'J': ds5_usb_fs_probe(2); break;
    case 'K': ds5_usb_fs_probe(3); break;
    case 'P': ds5_usb_fs_report(); break;
    default:
        log_info("USB CMD unknown 0x%02x", c);
        break;
    }
}

void ds5_usb_cmd(u8 c)
{
    fs_cmd_pending = c;
}

/* 调试用：开机就启动 USB（不做模式切换），保证主机侧随时可发命令 */
void ds5_usb_autostart(void)
{
    log_info("USB autostart");
    usb_start(1, 0);
}

static void fs_cmd_timer_start(void)
{
    if (!fs_cmd_timer) {
        fs_cmd_timer = sys_timer_add(NULL, fs_cmd_tick, 100);
    }
}

void ds5_usb_fs_probe(u32 mode)
{
    u32 devctl;

    fs_probe_mode = mode;
    log_info("FS_PROBE switch -> mode=%u", (unsigned)mode);

    usb_pause(1);
    os_time_dly(10);                 /* 约 100ms，让主机看到断开 */

    devctl = usb_read_devctl(1);
    switch (mode) {
    case 1:
        usb_ds5_power_init = 0x40;
        usb_write_devctl(1, devctl & ~BIT(1));
        break;
    case 2:
        usb_ds5_power_init = 0x40;
        usb_write_devctl(1, devctl | BIT(1));
        break;
    case 3:
        usb_ds5_power_init = 0x60;
        usb_write_devctl(1, devctl | BIT(1));
        break;
    default:
        usb_ds5_power_init = 0x60;
        usb_write_devctl(1, devctl & ~BIT(1));
        break;
    }

    usb_start(1, 0);
    usb_g_set_sof_hander(1, 0, fs_sof_cb);
    usb_sofie_enable(1);

    if (!fs_probe_timer) {
        fs_probe_timer = sys_timer_add(NULL, fs_probe_tick, 1000);
    }
    fs_probe_report("started");
}

/* 串口 RX 不可靠时的自驱动版本：开机即启动 USB，之后每 6 秒循环切换
 * HS -> FS -> FS+DEVCTL -> HS+DEVCTL，速度由产品名字符串上报（见 descriptor.c）。*/
static u8 fs_auto_mode;
static u16 fs_auto_timer;

static void fs_auto_tick(void *priv)
{
    (void)priv;
    fs_auto_mode = (fs_auto_mode + 1) & 3;
    ds5_usb_fs_probe(fs_auto_mode);
}

void ds5_usb_fs_autostart(void)
{
    if (fs_auto_timer) {
        return;
    }
    log_info("FS_PROBE autostart");
    usb_start(1, 0);
    usb_g_set_sof_hander(1, 0, fs_sof_cb);
    usb_sofie_enable(1);
    if (!fs_probe_timer) {
        fs_probe_timer = sys_timer_add(NULL, fs_probe_tick, 1000);
    }
    fs_auto_timer = sys_timer_add(NULL, fs_auto_tick, 6000);
}
