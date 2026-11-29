/* GIP 厂商 ISO 音频，移植自 BL616 src/usb_gamepad.c（minimal GIP + XBOX_GIP_ISO_AUDIO）
 *
 * 接口 1 alt0：无端点；alt1：ISO OUT 0x03 / ISO IN 0x82，interval 1ms。
 * OUT 包 198B：cmd 0x60, opts, seq, 3 字节 varint 长度（C0 81 00 = 192），
 *              PCM 从第 6 字节开始，48kHz 立体声 s16le，48 帧。
 * IN  包 54B ：cmd 0x60, 0x21, seq, len(0x32), flow(le16), 24 个 24kHz 单声道采样。
 */
#define LOG_TAG_CONST       USB
#define LOG_TAG             "[GIP_AUDIO]"
#define LOG_INFO_ENABLE
#include "debug.h"

#include "system/includes.h"
#include "usb/device/usb_stack.h"
#include "asm/usb.h"
#include "gip_audio.h"
#include "usb_config.h"
#include "os_api.h"
#include "task.h"
#include "opus.h"
#include "opus_pi32v2.h"

/* 蓝牙侧：打开/关闭手柄麦克风流（DS5 0x32 输出报文） */
extern void ds5_bt_mic_status(int enable);
extern void ds5_report_set_mic_enabled(u8 enabled);
extern void ds5_inactive_set_audio(u8 on);

#define GIP_ISO_STEREO_PCM  192
#define GIP_ISO_CAP_SAMPLES 24
#define GIP_MIC_RING        1920    /* 40ms @ 48kHz 单声道（4 帧 Opus，与 BL616 一致）*/

static s16 s_mic_ring[GIP_MIC_RING];
static s16 s_h1, s_h2, s_h3, s_h4;   /* 抽取 FIR 历史 */
static volatile u32 s_mic_under;     /* ISO IN 取不到麦克风数据的次数 */
static volatile u32 s_mic_wr;
static volatile u32 s_mic_rd;

static u8 s_iso_out_buf[GIP_ISO_OUT_MPS] __attribute__((aligned(4)));
/* USB FIFO 段（与 SDK 的 .usb_fifo 同区），保证 DMA 可达；不要用
 * usb_alloc_ep_dmabuffer()：它按端点号返回固定小块，0x81 落到 MSD 的 8 字节缓冲 */
static u8 s_iso_in_buf[GIP_ISO_IN_MPS]   __attribute__((section(".usb_fifo"), aligned(4)));
static u8 *s_iso_in_p;   /* 实际使用的 ISO IN 缓冲（优先用 SDK 的 DMA 缓冲）*/
static volatile u8  s_iso_alt1;
static u8  s_in_seq = 1;
static volatile u32 s_out_pkts;
static volatile u32 s_out_frames;
static volatile u32 s_in_pkts;
static u32 s_last_flow;

void gip_mic_write(const s16 *samples, u32 count)
{
    u32 wr, rd, space, i;

    if (!samples || !count) {
        return;
    }
    wr = s_mic_wr;
    rd = s_mic_rd;
    space = (rd > wr) ? (rd - wr - 1u) : (GIP_MIC_RING - wr + rd - 1u);
    if (count > space) {
        count = space;          /* ring 满：丢弃本次剩余部分 */
    }
    if (!count) {
        return;
    }
    for (i = 0; i < count; i++) {
        s_mic_ring[wr] = samples[i];
        wr++;
        if (wr >= GIP_MIC_RING) {
            wr = 0;
        }
    }
    s_mic_wr = wr;
}

/* 取 n 个 24kHz 采样：decim 倍盒式平均（48k -> 24k 用 decim=2） */
static u32 gip_mic_take(s16 *out, u32 n, u32 decim)
{
    u32 need = n * decim;
    u32 rd = s_mic_rd;
    u32 wr = s_mic_wr;
    u32 avail = (wr >= rd) ? (wr - rd) : (GIP_MIC_RING - rd + wr);
    u32 i, j;

    if (!decim || avail < need) {
        return 0;
    }
    if (decim == 2) {
        /* 48k -> 24k：5 抽头低通 [1,3,4,3,1]/12，抑制混叠（盒式平均太弱） */
        s16 h1 = s_h1, h2 = s_h2, h3 = s_h3, h4 = s_h4;
        for (i = 0; i < n; i++) {
            s16 x0 = s_mic_ring[rd]; rd++; if (rd >= GIP_MIC_RING) rd = 0;
            s16 x1 = s_mic_ring[rd]; rd++; if (rd >= GIP_MIC_RING) rd = 0;
            s32 acc = (s32)h4 + 3 * (s32)h3 + 4 * (s32)h2 + 3 * (s32)h1 + (s32)x0;
            out[i] = (s16)(acc / 12);
            h4 = h3; h3 = h2; h2 = h1; h1 = x0;
            (void)x1;
        }
        s_h1 = h1; s_h2 = h2; s_h3 = h3; s_h4 = h4;
    } else {
        for (i = 0; i < n; i++) {
            s32 acc = 0;
            for (j = 0; j < decim; j++) {
                acc += s_mic_ring[rd];
                rd++;
                if (rd >= GIP_MIC_RING) {
                    rd = 0;
                }
            }
            out[i] = (s16)(acc / (s32)decim);
        }
    }
    s_mic_rd = rd;
    return n;
}

/* UAC1 麦克风用：直接取 48kHz 单声道采样（不抽取），供 usb.c 的 tx handler 使用 */
u32 gip_mic_take_48k(s16 *out, u32 n)
{
    return gip_mic_take(out, n, 1);
}

static OpusDecoder *s_mic_dec;
/* 复位请求：只能在解码任务里执行 opus_decoder_ctl，
 * 否则会和 opus_decode 并发访问同一解码器（实测触发断言崩溃）。*/
static volatile u8 s_mic_reset_req;
/* 麦克风 Opus 帧队列：BT 回调里只拷贝，解码放到 5ms 定时器任务里做，
 * 避免在 CPU1 的 BT 回调栈上跑 opus_decode（会栈溢出）。 */
#define GIP_MIC_Q_DEPTH  4
#define GIP_MIC_FRAME    96
static u8  s_mic_q[GIP_MIC_Q_DEPTH][GIP_MIC_FRAME];
static u8  s_mic_qlen[GIP_MIC_Q_DEPTH];
static volatile u8 s_mic_q_head, s_mic_q_tail;
static s16 s_mic_pcm[480];


void gip_mic_feed(const u8 *data, u16 len)
{
    u8 next;

    if (!data || len < 2) {
        return;
    }
    if (len > GIP_MIC_FRAME) {
        len = GIP_MIC_FRAME;
    }
    next = (u8)((s_mic_q_tail + 1) % GIP_MIC_Q_DEPTH);
    if (next == s_mic_q_head) {
        s_mic_q_head = (u8)((s_mic_q_head + 1) % GIP_MIC_Q_DEPTH);   /* 满则丢最旧 */
    }
    memcpy(s_mic_q[s_mic_q_tail], data, len);
    s_mic_qlen[s_mic_q_tail] = (u8)len;
    s_mic_q_tail = next;
}

/* 首包补发由 5ms 定时器任务调用；解码由 ds5_audio_opus_task 调用
 *（新建任务的栈申请在本 SDK 里会失败，因此复用已有任务）。 */
void gip_audio_prime(void);


/* 开/关麦克风流时复位解码器（同 BL616 的 OPUS_RESET_STATE），避免残留状态。*/
void gip_mic_reset(void)
{
    /* 只置标志，真正的 OPUS_RESET_STATE 放到解码任务里做 */
    s_mic_reset_req = 1;
    s_mic_q_head = s_mic_q_tail = 0;   /* 丢弃未解码的旧帧 */
    s_mic_rd = s_mic_wr = 0;
}

void gip_mic_decode(void)
{
    int n, err = 0;
    u8 head = s_mic_q_head;

    if (s_mic_reset_req) {
        s_mic_reset_req = 0;
        if (s_mic_dec) {
            opus_decoder_ctl(s_mic_dec, OPUS_RESET_STATE);
        }
        s_mic_q_head = s_mic_q_tail = 0;
    }

    if (head == s_mic_q_tail) {
        return;
    }
    if (!s_mic_dec) {
        s_mic_dec = opus_decoder_create(48000, 1, &err);
        if (err != OPUS_OK || !s_mic_dec) {
            s_mic_dec = NULL;
            printf("[GIP_AUDIO]mic decoder create err=%d\n", err);
            s_mic_q_head = s_mic_q_tail;
            return;
        }
        printf("[GIP_AUDIO]mic decoder ready\n");
    }
    n = opus_decode(s_mic_dec, s_mic_q[head], s_mic_qlen[head], s_mic_pcm, 480, 0);
    s_mic_q_head = (u8)((head + 1) % GIP_MIC_Q_DEPTH);
    if (n > 0) {
        gip_mic_write(s_mic_pcm, (u32)n);
    }
}

/* ISO IN 发送缓冲必须是 usb_alloc_ep_dmabuffer() 分配的 DMA 缓冲
 *（照 SDK uac2 的 open_mic：enable_ep(不带DIR) → intr_hander → ep_config → kick） */


static void gip_audio_fill_in(struct usb_device_t *usb_device)
{
    const usb_dev usb_id = usb_device2id(usb_device);
    u8 *d = s_iso_in_p ? s_iso_in_p : s_iso_in_buf;
    s16 mic[GIP_ISO_CAP_SAMPLES];
    u32 flow = s_last_flow ? s_last_flow : GIP_ISO_STEREO_PCM;

    if (!d) {
        return;
    }
    d[0] = 0x60;
    d[1] = 0x21;
    d[2] = s_in_seq;
    d[3] = (u8)(2 + GIP_ISO_CAP_SAMPLES * 2);         /* 0x32 */
    d[4] = (u8)(flow & 0xFF);                         /* flow = 渲染侧 PCM 字节数 */
    d[5] = (u8)(flow >> 8);
    if (!gip_mic_take(mic, GIP_ISO_CAP_SAMPLES, 2)) {
        memset(mic, 0, sizeof(mic));                  /* 麦克风未激活时发静音 */
        s_mic_under++;
    }
    memcpy(&d[6], mic, sizeof(mic));
    memset(&d[GIP_ISO_IN_PKT], 0, GIP_ISO_IN_MPS - GIP_ISO_IN_PKT);   /* 补零到端点最大包 */

    s_in_seq++;
    if (!s_in_seq) {
        s_in_seq = 1;
    }
    /* 关键：usb_g_iso_write() 的端点参数是**纯端点号（不含 DIR 位）**，
     * 与 SDK 的 MIC_ISO_EP_IN(3) / UVC_STREAM_EP_IN(4) 用法一致。
     * 之前误传 0x83（含 DIR），库内用它做数组下标 → 越界读到 0 → div0 复位。*/
    usb_g_iso_write(usb_id, GIP_ISO_EP_IN & 0x0F, NULL, GIP_ISO_IN_MPS);
    s_in_pkts++;
}

/* IN 传输完成回调：续发下一包 */
static void gip_audio_iso_in(struct usb_device_t *usb_device, u32 ep)
{
    if (!s_iso_alt1) {
        return;
    }
    gip_audio_fill_in(usb_device);
}

/* 首包已在 alt1 打开时同步发出，这里不再需要 */
void gip_audio_prime(void)
{
}


static void gip_audio_iso_out(struct usb_device_t *usb_device, u32 ep)
{
    const usb_dev usb_id = usb_device2id(usb_device);
    const u8 *p = s_iso_out_buf;
    u32 n = usb_g_iso_read(usb_id, GIP_ISO_EP_OUT, NULL, GIP_ISO_OUT_PKT, 0);
    u32 skip = 3, glen = 0, shift = 0, payload, frames;
    s16 lr[48 * 2];

    if (n < 6 || p[0] != 0x60) {
        return;
    }
    /* 变长长度字段：xboxgip 填 3 字节 "c0 81 00" = 192 */
    while (skip < n && shift < 28) {
        u8 b = p[skip++];
        glen |= (u32)(b & 0x7F) << shift;
        shift += 7;
        if (!(b & 0x80)) {
            break;
        }
    }
    if (skip >= n) {
        return;
    }
    payload = n - skip;
    if (glen && glen < payload) {
        payload = glen;
    }
    frames = payload / 4;
    if (frames > 48) {
        frames = 48;
    }
    if (!frames) {
        return;
    }
    memcpy(lr, p + skip, frames * 4);
    s_last_flow = frames * 4;
    s_out_pkts++;
    s_out_frames += frames;
    gip_audio_pcm_out(lr, frames);
}

void gip_audio_set_alt(struct usb_device_t *usb_device, u32 alt)
{
    const usb_dev usb_id = usb_device2id(usb_device);

    if (alt == 1) {
        s_out_pkts = 0;
        s_out_frames = 0;
        s_in_pkts = 0;
        s_mic_wr = 0;
        s_mic_rd = 0;
        s_iso_alt1 = 1;

        usb_g_set_intr_hander(usb_id, GIP_ISO_EP_OUT | USB_DIR_OUT, gip_audio_iso_out);
        usb_g_ep_config(usb_id, GIP_ISO_EP_OUT | USB_DIR_OUT, USB_ENDPOINT_XFER_ISOC, 1,
                        s_iso_out_buf, GIP_ISO_OUT_MPS);
        usb_set_intr_rxe(usb_id, GIP_ISO_EP_OUT);

                /* 照 SDK uac1 open_mic 的序列：enable_ep -> 取 DMA 缓冲 ->
         * 注册完成回调 -> ep_config -> 立即 kick 首包。 */
        usb_enable_ep(usb_id, GIP_ISO_EP_IN);
        if (!s_iso_in_p) {
            s_iso_in_p = usb_alloc_ep_dmabuffer(usb_id, GIP_ISO_EP_IN | USB_DIR_IN,
                                                GIP_ISO_IN_MPS);
            if (!s_iso_in_p) {
                s_iso_in_p = s_iso_in_buf;
            }
        }
        usb_g_set_intr_hander(usb_id, GIP_ISO_EP_IN | USB_DIR_IN, gip_audio_iso_in);
        usb_g_ep_config(usb_id, GIP_ISO_EP_IN | USB_DIR_IN, USB_ENDPOINT_XFER_ISOC, 1,
                        s_iso_in_p, GIP_ISO_IN_MPS);
        gip_audio_fill_in(usb_device);   /* 首包 kick */

        /* 关键：0x39 音频头的麦克风位必须同时置 0x7F，否则只要扬声器在
         * 出声，每个 0x39 都会告诉手柄"麦克风关闭"（0x7E），手柄推 2 秒
         * 麦克风帧就停（GIP 模式此前漏了这一步，DS 模式由 UAC 事件设置）。*/
        ds5_inactive_set_audio(1);
        ds5_report_set_mic_enabled(1);
        ds5_bt_mic_status(1);   /* 告诉手柄开始推送麦克风 Opus 帧 */
        printf("[GIP_AUDIO]iso audio alt1 open\n");
    } else {
        s_iso_alt1 = 0;
        usb_clr_intr_rxe(usb_id, GIP_ISO_EP_OUT);
        usb_g_set_intr_hander(usb_id, GIP_ISO_EP_OUT | USB_DIR_OUT, NULL);
        usb_clr_intr_txe(usb_id, GIP_ISO_EP_IN);
        usb_g_set_intr_hander(usb_id, GIP_ISO_EP_IN | USB_DIR_IN, NULL);
        usb_g_isr_wait_exit(usb_id);
        ds5_inactive_set_audio(0);
        ds5_report_set_mic_enabled(0);
        ds5_bt_mic_status(0);
        printf("[GIP_AUDIO]iso audio alt0 close, out=%u frames=%u in=%u\n",
               (unsigned)s_out_pkts, (unsigned)s_out_frames, (unsigned)s_in_pkts);
    }
}

/* 切模式前强制关闭 ISO：不能等主机发 SET_INTERFACE(alt0)。
 * 否则重枚举后残留的 ISO IN 中断会继续写已失效的 DMA 缓冲
 * → axi read reserved memory 复位。*/
void gip_audio_force_close(void)
{
    const usb_dev usb_id = 1;

    if (!s_iso_alt1) {
        return;
    }
    s_iso_alt1 = 0;
    usb_clr_intr_rxe(usb_id, GIP_ISO_EP_OUT);
    usb_g_set_intr_hander(usb_id, GIP_ISO_EP_OUT | USB_DIR_OUT, NULL);
    usb_clr_intr_txe(usb_id, GIP_ISO_EP_IN);
    usb_g_set_intr_hander(usb_id, GIP_ISO_EP_IN | USB_DIR_IN, NULL);
    usb_g_isr_wait_exit(usb_id);
    ds5_inactive_set_audio(0);
    ds5_report_set_mic_enabled(0);
    printf("[GIP_AUDIO]force close iso\n");
}

u8 gip_audio_alt1_active(void)
{
    return s_iso_alt1;
}

/* 切模式后清零统计，避免延续上一模式的计数。*/
void gip_audio_stats_reset(void)
{
    s_mic_under = 0;
    s_out_pkts = 0;
    s_out_frames = 0;
    s_in_pkts = 0;
    s_last_flow = 0;
}

u32 gip_audio_in_pkts(void)
{
    return s_in_pkts;
}

u32 gip_audio_mic_under(void)
{
    return s_mic_under;
}
