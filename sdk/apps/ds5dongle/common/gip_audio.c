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
#include "os_api.h"
#include "task.h"
#include "opus.h"
#include "opus_pi32v2.h"

/* 蓝牙侧：打开/关闭手柄麦克风流（DS5 0x32 输出报文） */
extern void ds5_bt_mic_status(int enable);

#define GIP_ISO_STEREO_PCM  192
#define GIP_ISO_CAP_SAMPLES 24
#define GIP_MIC_RING        4800    /* 100ms @ 48kHz 单声道 */

static s16 s_mic_ring[GIP_MIC_RING];
static volatile u32 s_mic_wr;
static volatile u32 s_mic_rd;

static u8 s_iso_out_buf[GIP_ISO_OUT_MPS] __attribute__((aligned(4)));
static u8 s_iso_in_buf[GIP_ISO_IN_MPS]   __attribute__((aligned(4)));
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
    s_mic_rd = rd;
    return n;
}

static OpusDecoder *s_mic_dec;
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

/* 定时器任务上下文调用：解一帧 */
void gip_audio_prime(void);

/* 专用麦克风解码任务：opus_decode 需要几 KB 栈，定时器和 BT 回调的栈都不够 */
static void gip_mic_task(void *priv)
{
    (void)priv;
    while (1) {
        gip_audio_prime();      /* alt1 打开后补发首包（任务上下文，安全） */
        if (s_mic_q_head != s_mic_q_tail) {
            gip_mic_decode();
        } else {
            os_time_dly(1);
        }
    }
}

static void gip_mic_task_start(void)
{
    static u8 started;

    if (!started) {
        started = 1;
        if (task_create(gip_mic_task, NULL, "gip_mic")) {
            printf("[GIP_AUDIO]gip_mic task create failed\n");
        }
    }
}

void gip_mic_decode(void)
{
    int n, err = 0;
    u8 head = s_mic_q_head;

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

static void gip_audio_fill_in(struct usb_device_t *usb_device)
{
    const usb_dev usb_id = usb_device2id(usb_device);
    u8 *d = s_iso_in_buf;
    s16 mic[GIP_ISO_CAP_SAMPLES];
    u32 flow = s_last_flow ? s_last_flow : GIP_ISO_STEREO_PCM;

    d[0] = 0x60;
    d[1] = 0x21;
    d[2] = s_in_seq;
    d[3] = (u8)(2 + GIP_ISO_CAP_SAMPLES * 2);         /* 0x32 */
    d[4] = (u8)(flow & 0xFF);                         /* flow = 渲染侧 PCM 字节数 */
    d[5] = (u8)(flow >> 8);
    if (!gip_mic_take(mic, GIP_ISO_CAP_SAMPLES, 2)) {
        memset(mic, 0, sizeof(mic));                  /* 麦克风未激活时发静音 */
    }
    memcpy(&d[6], mic, sizeof(mic));

    s_in_seq++;
    if (!s_in_seq) {
        s_in_seq = 1;
    }
    /* 传显式缓冲（此路径已验证不崩；NULL 缓冲曾触发 div0） */
    usb_g_iso_write(usb_id, GIP_ISO_EP_IN, d, GIP_ISO_IN_PKT);
    s_in_pkts++;
}

/* SOF 回调只在端点有传输完成时才来，因此首包必须由任务上下文补发 */
static volatile u8 s_prime_needed;
static struct usb_device_t *s_iso_dev;

void gip_audio_prime(void)
{
    if (!s_prime_needed || !s_iso_alt1 || !s_iso_dev) {
        return;
    }
    s_prime_needed = 0;
    gip_audio_fill_in(s_iso_dev);
}

static void gip_audio_iso_in(struct usb_device_t *usb_device, u32 ep)
{
    if (!s_iso_alt1) {
        return;
    }
    gip_audio_fill_in(usb_device);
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

        usb_g_ep_config(usb_id, GIP_ISO_EP_IN | USB_DIR_IN, USB_ENDPOINT_XFER_ISOC, 1,
                        s_iso_in_buf, GIP_ISO_IN_MPS);
        usb_enable_ep(usb_id, GIP_ISO_EP_IN);
        usb_g_set_intr_hander(usb_id, GIP_ISO_EP_IN | USB_DIR_IN, gip_audio_iso_in);
        s_prime_needed = 1;     /* 首包由 gip_mic 任务补发（不能在 SET_INTERFACE 里写） */
        s_iso_dev = usb_device;

        ds5_bt_mic_status(1);   /* 告诉手柄开始推送麦克风 Opus 帧 */
        gip_mic_task_start();
        printf("[GIP_AUDIO]iso audio alt1 open\n");
    } else {
        s_iso_alt1 = 0;
        usb_clr_intr_rxe(usb_id, GIP_ISO_EP_OUT);
        usb_g_set_intr_hander(usb_id, GIP_ISO_EP_OUT | USB_DIR_OUT, NULL);
        usb_g_set_intr_hander(usb_id, GIP_ISO_EP_IN | USB_DIR_IN, NULL);
        s_prime_needed = 0;
        ds5_bt_mic_status(0);
        printf("[GIP_AUDIO]iso audio alt0 close, out=%u frames=%u in=%u\n",
               (unsigned)s_out_pkts, (unsigned)s_out_frames, (unsigned)s_in_pkts);
    }
}

u8 gip_audio_alt1_active(void)
{
    return s_iso_alt1;
}

u32 gip_audio_in_pkts(void)
{
    return s_in_pkts;
}
