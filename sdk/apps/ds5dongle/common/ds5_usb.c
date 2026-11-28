//
// Created by awalol on 2026/9/30.
//
#define LOG_TAG "[DS5_HID]"
#define LOG_ERROR_ENABLE
#define LOG_WARN_ENABLE
#define LOG_INFO_ENABLE
#define LOG_DEBUG_ENABLE
#include "debug.h"
#include "app_config.h"

#include "task.h"
#include "os/os_api.h"
#include "usb/device/custom_hid.h"
#include "ds5_report.h"
#include "ds5_usb.h"
#include "usb.h"

static u8 state_data[64];

static bool task_created = false;
static OS_SEM hid_tx_sem;
static u16 s_rate_timer;

/* 输入上报"有新数据才发"（仅实时档位用）：controller 每次上报输入时置位 */
static volatile u8 s_input_dirty;
static volatile u32 s_ready_fail;   /* 端点忙次数（诊断）*/
static volatile u8  s_mic_was_opened;  /* 曾开过麦克风：降速后自动恢复 */
static volatile u8  s_resync_pending;  /* 需要做一次 USB 重新枚举 */

void ds5_usb_note_mic_opened(void)
{
    s_mic_was_opened = 1;
}

/* 回报率档位（对标 BL616 的 polling rate 三档 + 实时档）
 *   0 = 250 Hz（默认，BL616 CFG_DEFAULT_POLLING_RATE_MODE=0）
 *   1 = 500 Hz
 *   2 = 1000 Hz
 *   3 = 实时：手柄蓝牙上报多少就上报多少 */
#ifndef DS5_POLL_RATE_DEFAULT
#define DS5_POLL_RATE_DEFAULT 0
#endif

#define DS5_RATE_REALTIME 3

static volatile u8 s_rate_mode = DS5_POLL_RATE_DEFAULT;

/* 端点 bInterval 覆盖值（0 = 用 SDK 默认）：
 *   250Hz -> FS 2ms / HS 2ms；500Hz -> FS 1ms / HS 1ms；
 *   1000Hz -> FS 1ms(上限) / HS 0.5ms；实时档同 1000Hz 端点。
 * 这些值供 SDK 的 custom_hid 描述符生成读取。*/
u8 ds5_hid_interval_fs;
u8 ds5_hid_interval_hs;

static void hid_interval_apply(u8 mode)
{
    /* DS 模式只做高速（全速仅用于 GIP），因此只设置 HS 的 bInterval：
     * HS 的 bInterval = 2^(N-1) * 125us
     *   250Hz -> N=5 (2ms)  500Hz -> N=4 (1ms)  1000Hz/实时 -> N=3 (0.5ms) */
    ds5_hid_interval_fs = 0;              /* 保持 SDK 默认（全速不走这条路） */
    switch (mode) {
    case 0:  ds5_hid_interval_hs = 5; break;
    case 1:  ds5_hid_interval_hs = 4; break;
    default: ds5_hid_interval_hs = 3; break;
    }
}

/* 节拍改用 USB SOF（主机真实时间基）：
 * 之前用 sys_timer 做节拍，但它的周期与 sys_timer_get_ms() 共用同一时基，
 * 实际比墙钟快约 1.2 倍（标称 1ms 实为 ~0.83ms），250Hz 于是变成 ~300Hz，
 * 且自校准用同一把尺子也测不出偏差。SOF 由主机产生，绝对准确。
 *   HS: 每 125us 一个 SOF -> 8000/s
 *   FS: 每 1ms   一个 SOF -> 1000/s
 * 250/500/1000Hz 分别按 32/16/8（HS）或 4/2/1（FS）个 SOF 发送一次。*/
static volatile u32 hid_sof_cnt;
static volatile u32 hid_sof_hit;    /* 节拍命中次数（诊断）*/
static volatile u32 hid_tick_evt;   /* 节拍事件计数（任务侧轮询用）*/
static volatile u32 hid_sof_rate = 8000;      /* 每秒 SOF 数，用于统计与自检 */
static u32 hid_sof_win;

void ds5_usb_sof_handler(struct usb_device_t *usb_device, u32 ep, u32 frame)
{
    (void)usb_device;
    (void)ep;
    (void)frame;

    hid_sof_cnt++;

    if (s_rate_mode == DS5_RATE_REALTIME) {
        return;                               /* 实时档由输入驱动，不用 SOF 节拍 */
    }

    u32 div;
    if (s_rate_mode == 0) {
        div = (hid_sof_rate > 2000) ? 32 : 4;          /* 250Hz */
    } else if (s_rate_mode == 1) {
        div = (hid_sof_rate > 2000) ? 16 : 2;          /* 500Hz */
    } else {
        div = (hid_sof_rate > 2000) ? 8 : 1;           /* 1000Hz */
    }
    if ((hid_sof_cnt % div) == 0) {
        hid_sof_hit++;
        hid_tick_evt++;          /* 无锁计数：任务侧轮询，避免 ISR 里 os_sem_post 不可靠 */
    }
}

/* 每秒统计一次真实 SOF 频率（自检用，不参与节拍） */
static void hid_sof_rate_log(void *priv)
{
    (void)priv;
    u32 n = hid_sof_cnt - hid_sof_win;
    hid_sof_win = hid_sof_cnt;
    if (n) {
        hid_sof_rate = n;
        log_info("sof/s=%u hit/s=%u div_rate=%u mode=%u",
                 (unsigned)n, (unsigned)hid_sof_hit,
                 (unsigned)(n / ((s_rate_mode == 0) ? 32 : (s_rate_mode == 1) ? 16 : 8)),
                 (unsigned)s_rate_mode);
        hid_sof_hit = 0;
    }
}

static void hid_rate_timer_stop(void)
{
    if (s_rate_timer) {
        sys_timer_del(s_rate_timer);
        s_rate_timer = 0;
    }
}

static void hid_rate_timer_start(u8 mode)
{
    hid_rate_timer_stop();
    if (mode == DS5_RATE_REALTIME) {
        return;
    }
    s_rate_timer = sys_timer_add(NULL, hid_sof_rate_log, 1000);   /* 每秒一次自检日志 */
}

void ds5_usb_set_poll_rate(u8 mode)
{
    if (mode > DS5_RATE_REALTIME) {
        mode = 0;
    }
    s_rate_mode = mode;
    hid_interval_apply(mode);
    hid_rate_timer_start(mode);
    log_info("HID poll rate mode=%u (hs_iv=%u)", (unsigned)mode,
             (unsigned)ds5_hid_interval_hs);
    /* 描述符 bInterval 只在枚举时生效，且必须对上电时序无副作用：
     * 先撤掉设备再重新枚举，主机立即看到新的轮询间隔。*/
    usb_pause(1);
    usb_start(1, 0);
}

void ds5_usb_input_dirty(void)
{
    s_input_dirty = 1;
}

void ds5_usb_tx_done(void)
{
    os_sem_post(&hid_tx_sem);
}

static void ds5_hid_report_task(void* priv)
{
    while (1)
    {
        if (s_resync_pending)
        {
            s_resync_pending = 0;
            s_mic_was_opened = 0;
            log_info("USB re-enum for rate recovery");
            usb_pause(1);
            usb_start(1, 0);
            delay_us(2000);
            continue;
        }

        if (!custom_hid_get_ready(1))
        {
            s_ready_fail++;
            /* 用 100us 轮询代替 10ms 信号量等待：一旦主机取走上一包就立刻继续，
             * 否则高回报率下会被 10ms 超时拖成大台阶（实测 500Hz 会掉到 100）。*/
            delay_us(100);
            continue;
        }

        static u32 tick_seen;

        if (s_rate_mode == DS5_RATE_REALTIME)
        {
            /* 实时档：手柄上来一帧就上报一帧 */
            if (!s_input_dirty)
            {
                delay_us(200);
                continue;
            }
            s_input_dirty = 0;
        }
        else
        {
            /* 固定档：轮询 SOF 节拍计数（ISR 里投信号量在跨核场景下不可靠），
             * 200us 轮询一次，对 1kHz 档也有足够分辨率。*/
            if (hid_tick_evt == tick_seen)
            {
                delay_us(200);
                continue;
            }
            tick_seen = hid_tick_evt;
        }

        ds5_report_state_copy(state_data + 1, 63);

        u32 len = custom_hid_tx_data(1, state_data, sizeof(state_data));

        if (len == sizeof(state_data))
        {
            /* 设备侧实际发送速率（每秒一条），用于和主机测得的回报率核对 */
            static u32 tx_n, tx_ms;
            u32 now_ms = sys_timer_get_ms();
            tx_n++;
            if (!tx_ms) {
                tx_ms = now_ms;
            } else if ((u32)(now_ms - tx_ms) >= 1000) {
                log_info("hid tx/s=%u busy/s=%u mode=%u", (unsigned)tx_n,
                         (unsigned)s_ready_fail, (unsigned)s_rate_mode);

                /* 麦克风场景：Windows 不切 alt=0 时 USB 带宽不释放，回报率回不到高位。
                 * 对齐 BL616 关流恢复的效果：开过麦克风且明显降速时，
                 * 做一次 USB 重新枚举让主机重新分配带宽。*/
                if (!s_resync_pending && s_mic_was_opened &&
                    s_rate_mode != DS5_RATE_REALTIME) {
                    u32 target = (s_rate_mode == 0) ? 250u :
                                 ((s_rate_mode == 1) ? 500u : 1000u);
                    if (tx_n < (target * 3) / 4) {
                        s_resync_pending = 1;
                        log_info("rate low (%u/%u), schedule USB re-enum",
                                 (unsigned)tx_n, (unsigned)target);
                    }
                }
                s_ready_fail = 0;
                tx_n = 0;
                tx_ms = now_ms;
            }
        }
        else
        {
            os_time_dly(1); // 失败后退让，避免连续重试
            log_error("HID report data size mismatch: %d", len);
        }
    }
}

void ds5_usb_get_report(u8* buf, u32 len)
{
    ds5_report_feature_copy(buf[0],buf + 1,len - 1);
}

void ds5_usb_set_report(u8* buf, u32 len)
{
}

/* 对齐 BL616 的 stealth primer：USB 枚举后先丢���主机的前 N 个初始输出帧，
 * 避免 Windows/Steam 的初始 LED/音量覆盖我们连接时下发的 primer。*/
#define DS5_STEALTH_FRAMES  5
static u8 s_stealth_left;

void ds5_usb_stealth_reset(void)
{
    s_stealth_left = DS5_STEALTH_FRAMES;
}

void ds5_usb_interrupt(u8* buf, u32 len)
{
    if (s_stealth_left) {
        s_stealth_left--;
        if (s_stealth_left == 0) {
            log_info("stealth: forwarding host output now");
        }
        return;
    }

    switch (buf[0])
    {
    case 0x02:
        {
            SetStateData state;
            memcpy(&state,buf + 1,len - 1);
            ds5_report_send_state(&state);
            break;
        }
    default:
        break;
    }
}

void ds5_usb_init()
{
    memset(state_data, 0, sizeof(state_data));
    state_data[0] = 0x01; // USB Input Report ID
    ds5_report_state_reset();

    if (task_created)
    {
        return;
    }
    os_sem_create(&hid_tx_sem, 0);
    int err = task_create(ds5_hid_report_task, NULL, "hid_report");
    if (err)
    {
        log_error("HID report task create failed: %d\n", err);
        return;
    }
    task_created = true;
    hid_interval_apply(s_rate_mode);     /* 默认档的端点 bInterval */
    hid_rate_timer_start(s_rate_mode);   /* 固定档位：启动节拍定时器 */
    log_info("hid_report task created (rate mode %u)", (unsigned)s_rate_mode);
}
