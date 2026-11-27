//
// Created by awalol on 2026/10/1.
//
#define LOG_TAG "[DS5_AUDIO]"
#define LOG_ERROR_ENABLE
#define LOG_WARN_ENABLE
#define LOG_INFO_ENABLE
#define LOG_DEBUG_ENABLE
#include "debug.h"
#include "ds5_audio.h"
#include "circular_buf.h"
#include "ds5_report.h"
#include "os_api.h"
#include "queue.h"
#include "task.h"
#include "asm/src.h"
#include "opus.h"
#include "opus_pi32v2.h"
#include "gip_audio.h"

#define UAC_CBUF_SIZE (1 * 1024)
#define UAC_CHANNELS 4
#define UAC_FRAME_BYTES (UAC_CHANNELS * sizeof(s16))
#define UAC_INPUT_FRAMES 48

#define HAPTICS_BUF_SIZE 64
#define HAPTICS_CHANNELS 2

#define SPEAKER_BUF_SIZE (480 * 2)
#define SPEAKER_OPUS_SIZE 200
#define SPEAKER_CHANNELS 2
#define SPEAKER_PCM_QUEUE_DEPTH 4    /* 2 太浅：一次 20ms 掉期就会被生产者覆盖 -> 停顿+爆音 */

/* 扬声器关闭后补发的静音周期数（与 BL616 一致） */
#ifndef ENCODE_TIMEOUT_MS
#define ENCODE_TIMEOUT_MS 15   /* 单帧编码超过该值即复位编码器（BL616 的看门狗阈值）*/
#endif
#define SPK_TAIL_CYCLES 3    /* 关闭后补发的静音周期（与 BL616 一致）*/
static u8 spk_tail;

#ifndef HAPTICS_GAIN
#define HAPTICS_GAIN 1.0f   /* 触觉增益：对齐 BL616 CFG_DEFAULT_HAPTICS_GAIN=1.0 */
#endif

#define PACKET_MODE 2

/* 高频诊断日志：会占用串口数毫秒并造成 30ms 音频空档，release 必须关闭 */
#define AUDIO_VERBOSE_LOG 0      /* 诊断日志：会让音频出现 30ms 空档，release 必须 0 */

/* 杰理 SRC 驱动引用的全局配置：完整 SDK 由 sdk/audio/log_config/lib_media_config.c
   提供，本工程没有编译该文件。数值是驱动内部输入缓冲的每通道帧数。*/
const int config_resample_pcm_frame_buffer = 256;

static cbuffer_t uac_cbuf;
static u8 uac_buf[UAC_CBUF_SIZE];
static OS_SEM uac_sem;
static OS_SEM opus_sem;
static volatile bool task_created = false;

/* 诊断计数：每秒打印一次，确认上游送数速率是否符合实时 */
static volatile u32 st_rx_bytes, st_in_frames, st_src_frames, st_elements;
static u32 st_drops;   /* PCM 队列溢出丢帧计数（对应"停顿+爆音"） */
static u32 st_log_ms;

static void* haptics_src;
static s16 haptics_src_in[UAC_INPUT_FRAMES * HAPTICS_CHANNELS];
static s8 haptics_buf[HAPTICS_BUF_SIZE];
static u8 haptics_buf_pos;
static u32 haptics_src_out_cnt;


/* ---- 扬声器 512 -> 480 多相 sinc 重采样（与 BL616 参考实现一致） ----
 * 主机侧 48kHz，每 512 帧(10.67ms)累加一次，重采样成 480 帧(10ms)一帧 Opus。
 * 系数为离线计算的 q15 定点，运行时只有 int32 乘加，无需浮点库。*/
#define SPK_RESAMPLE     1      /* 1 = 512->480 重采样（BL616 做法，必须有）；0 = 仅用于实验 */
#if SPK_RESAMPLE
#define SPK_IN_FRAMES    512
#else
#define SPK_IN_FRAMES    480
#endif
#define SPK_OUT_FRAMES   480
#define SINC_HALF_TAPS   4
#define SINC_TAPS        8
#define RESAMP_PHASES    15

static const s16 sinc_q15[RESAMP_PHASES][SINC_TAPS] = {
    {    76,   -640,   1463,  30721,   2035,  -1434,    620,    -73},
    {    51,   -313,      0,  30216,   4234,  -2133,    799,    -86},
    {    25,      0,  -1266,  29378,   6562,  -2787,    953,    -97},
    {     0,    289,  -2329,  28228,   8982,  -3374,   1076,   -104},
    {   -24,    547,  -3185,  26789,  11455,  -3870,   1163,   -107},
    {   -46,    768,  -3834,  25091,  13939,  -4254,   1210,   -106},
    {   -65,    948,  -4281,  23165,  16394,  -4505,   1214,   -102},
    {   -81,   1083,  -4534,  21048,  18777,  -4604,   1172,    -93},
    {   -93,   1172,  -4604,  18777,  21048,  -4534,   1083,    -81},
    {  -102,   1214,  -4505,  16394,  23165,  -4281,    948,    -65},
    {  -106,   1210,  -4254,  13939,  25091,  -3834,    768,    -46},
    {  -107,   1163,  -3870,  11455,  26789,  -3185,    547,    -24},
    {  -104,   1076,  -3374,   8982,  28228,  -2329,    289,      0},
    {   -97,    953,  -2787,   6562,  29378,  -1266,      0,     25},
    {   -86,    799,  -2133,   4234,  30216,      0,   -313,     51},
};

/* 编码器声道跟随耳麦（BL616: 无耳麦 1ch、有耳麦 2ch） */
static OpusEncoder *opus_enc;
static int enc_channels = 1;
static s16 spk_mono_in[SPK_IN_FRAMES];
static s16 spk_mono_out[SPK_OUT_FRAMES];

static s16 spk_acc_in[SPK_IN_FRAMES * 2];
static s16 spk_resamp_out[SPK_OUT_FRAMES * 2];
static u32 spk_acc_pos;      /* 已累加帧数 */

static void resample_512_480(const s16 *in, s16 *out) __attribute__((unused));
static void resample_512_480(const s16 *in, s16 *out)
{
    for (int i = 0; i < SPK_OUT_FRAMES; i++) {
        u32 src_pos = (u32)i * 16;
        int center = (int)(src_pos / RESAMP_PHASES);
        int phase  = (int)(src_pos % RESAMP_PHASES);
        const s16 *c = sinc_q15[phase];
        s32 sum_l = (1 << 14);
        s32 sum_r = (1 << 14);

        for (int t = 0; t < SINC_TAPS; t++) {
            int idx = center - (SINC_HALF_TAPS - 1) + t;
            if (idx < 0) {
                idx = 0;
            } else if (idx >= SPK_IN_FRAMES) {
                idx = SPK_IN_FRAMES - 1;
            }
            sum_l += (s32)in[idx * 2 + 0] * c[t];
            sum_r += (s32)in[idx * 2 + 1] * c[t];
        }
        out[i * 2 + 0] = (s16)(sum_l >> 15);
        out[i * 2 + 1] = (s16)(sum_r >> 15);
    }
}

/* 单声道版 512->480（编码器 1ch 时使用） */
static void resample_512_480_mono(const s16 *in, s16 *out) __attribute__((unused));
static void resample_512_480_mono(const s16 *in, s16 *out)
{
    for (int i = 0; i < SPK_OUT_FRAMES; i++) {
        u32 src_pos = (u32)i * 16;
        int center = (int)(src_pos / RESAMP_PHASES);
        int phase  = (int)(src_pos % RESAMP_PHASES);
        const s16 *c = sinc_q15[phase];
        s32 sum = (1 << 14);
        for (int t = 0; t < SINC_TAPS; t++) {
            int idx = center - (SINC_HALF_TAPS - 1) + t;
            if (idx < 0) idx = 0;
            else if (idx >= SPK_IN_FRAMES) idx = SPK_IN_FRAMES - 1;
            sum += (s32)in[idx] * c[t];
        }
        out[i] = (s16)(sum >> 15);
    }
}

/* 立体声 -> 单声道下混（480 帧） */
static void downmix_512_mono(const s16 *in, s16 *out)
{
    for (int i = 0; i < SPK_IN_FRAMES; i++) {
        out[i] = (s16)((in[i * 2] + in[i * 2 + 1]) / 2);
    }
}

/* 编码器创建 + 参数（BL616 一致，除有意偏离的码率/复杂度/带宽） */
static int encoder_open(int channels)
{
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(48000, channels,
                                           OPUS_APPLICATION_RESTRICTED_CELT, &err);
    if (err != 0 || !enc) {
        log_error("opus encoder create failed: %d", err);
        return -1;
    }
    opus_encoder_ctl(enc, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(160000));
    opus_encoder_ctl(enc, OPUS_SET_VBR(1));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(3));
    opus_encoder_ctl(enc, OPUS_SET_PREDICTION_DISABLED(1));
    opus_encoder_ctl(enc, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_SUPERWIDEBAND));  /* 对齐 BL616：12kHz 截止 */
    opus_enc = enc;
    enc_channels = channels;
    return 0;
}

/* 耳麦插拔：切换 1ch/2ch（BL616 的 encoder_reinit 语义） */
void ds5_audio_set_headset(u8 plugged)
{
    int want = plugged ? 2 : 1;
    if (!opus_enc || want == enc_channels) {
        return;
    }
    OpusEncoder *old = opus_enc;
    opus_enc = NULL;
    if (encoder_open(want) != 0) {
        opus_enc = old;         /* 失败则保留原编码器 */
        return;
    }
    if (old) {
        opus_encoder_destroy(old);
    }
}

static u32 speaker_src_out_cnt;
static s16 speaker_src_in[UAC_INPUT_FRAMES * HAPTICS_CHANNELS];   /* 提取出的 ch1/2（重采样前） */
static queue_t spk_raw_queue;              /* 512 帧原始 PCM（重采样前） */
typedef struct
{
    s16 data[SPK_IN_FRAMES * 2];           /* 512 帧立体声，重采样在编码任务内做 */
} raw_element;

static struct
{
    bool fresh;
    s8 data[64];
} haptics_slot[2];

static struct
{
    bool fresh;
    u8 data[200];
} speaker_slot[2];

void ds5_audio_rx(u8* data, u32 size)
{
    // keep 384

    if (!task_created)
    {
        return;
    }

    st_rx_bytes += size;
    if (cbuf_is_write_able(&uac_cbuf, size) < size)
    {
        return;
    }
    if (cbuf_write(&uac_cbuf, data, size) == size)
    {
        os_sem_post(&uac_sem);
    }
}

static void ds5_bt_audio_send()
{
    /* 发送间隔统计：手柄侧真正关心的是"相邻两个 0x39 的间隔"。
     * 正常约 21.3ms；若出现 >=26ms，就是可听的空档（停顿）。*/
    {
        static u32 last_ms, gap_max, gap_n, gap_cnt;
        u32 now = sys_timer_get_ms();
        if (last_ms) {
            u32 gap = now - last_ms;
            if (gap > gap_max) {
                gap_max = gap;
            }
            if (gap >= 26) {
                gap_cnt++;
#if AUDIO_VERBOSE_LOG
                log_error("39 gap %ums (count=%u)", (unsigned)gap, (unsigned)gap_cnt);
#endif
            }
            if (++gap_n >= 500) {
                log_info("39 gap max=%ums n=%u", (unsigned)gap_max, (unsigned)gap_n);
                gap_n = 0;
                gap_max = 0;
            }
        }
        last_ms = now;
    }


    if (!haptics_slot[1].fresh || !speaker_slot[1].fresh)
    {
        return;
    }
    haptics_slot[0].fresh = false;
    haptics_slot[1].fresh = false;
    speaker_slot[0].fresh = false;
    speaker_slot[1].fresh = false;
    /* 只用 0x39 双帧音频（PACKET_MODE 2），0x35/0x36 已删除 */
    ds5_report_send_double_speaker_haptics(
        speaker_slot[0].data,
        speaker_slot[1].data,
        haptics_slot[0].data,
        haptics_slot[1].data
        );
}

/* 硬件 SRC 的输出回调：在调用 src_base_write / src_base_push_data_out 的任务
   上下文里被同步调用，必须返回本次消费的全部字节数。*/
static int haptics_src_output(void* priv, void* data, int len)
{
    s16* pcm = (s16*)data;
    int samples = len / sizeof(s16); // 交织的 2 声道

    if (haptics_src_out_cnt < 4)
    {
        haptics_src_out_cnt++;
        log_info("haptics src out: %d bytes", len);
    }

    for (int i = 0; i < samples; i++)
    {
        float sample = pcm[i] * (127.0f * HAPTICS_GAIN / 32768.0f);
        int v = (int)sample;
        if (v > 127)
        {
            v = 127;
        }
        else if (v < -128)
        {
            v = -128;
        }

        haptics_buf[haptics_buf_pos++] = (s8)v;

        if (haptics_buf_pos == HAPTICS_BUF_SIZE)
        {
            haptics_buf_pos = 0;
            if (PACKET_MODE == 1)
            {
                memcpy(haptics_slot[1].data,haptics_buf,HAPTICS_BUF_SIZE);
                haptics_slot[1].fresh = true;
                ds5_bt_audio_send();
            }
            if (PACKET_MODE == 2){
                if (!haptics_slot[0].fresh) {
                    memcpy(haptics_slot[0].data,haptics_buf, HAPTICS_BUF_SIZE);
                    haptics_slot[0].fresh = true;
                }else if (!haptics_slot[1].fresh) {
                    memcpy(haptics_slot[1].data,haptics_buf, HAPTICS_BUF_SIZE);
                    haptics_slot[1].fresh = true;
                    ds5_bt_audio_send();
                }
            }
        }
    }

    return len;
}


static void ds5_audio_task(void* priv)
{
    s16 buffer[UAC_INPUT_FRAMES * UAC_CHANNELS];

    while (1)
    {
        os_sem_set(&uac_sem, 0);
        u32 frames = cbuf_get_data_len(&uac_cbuf) / UAC_FRAME_BYTES;
        if (frames < UAC_INPUT_FRAMES)
        {
            os_sem_pend(&uac_sem, 0);
            continue;
        }

        int rlen = cbuf_read(&uac_cbuf, buffer, UAC_INPUT_FRAMES * UAC_FRAME_BYTES) / UAC_FRAME_BYTES;
        if (rlen != UAC_INPUT_FRAMES)
        {
            continue;
        }
        st_in_frames += UAC_INPUT_FRAMES;

        /* 每秒一条统计：确认主机送数速率是否符合实时（正常 48k 帧/秒） */
        {
            u32 now = sys_timer_get_ms();
            if (st_log_ms == 0) {
                st_log_ms = now;
            } else if (now - st_log_ms >= 1000) {
                u32 dt = now - st_log_ms;
#if AUDIO_VERBOSE_LOG
                log_info("RX %u B/s in %u fr/s src %u fr/s elem %u/s",
                         (unsigned)(st_rx_bytes * 1000 / dt),
                         (unsigned)(st_in_frames * 1000 / dt),
                         (unsigned)(st_src_frames * 1000 / dt),
                         (unsigned)(st_elements * 1000 / dt));
#endif
                st_rx_bytes = 0;
                st_in_frames = 0;
                st_src_frames = 0;
                st_elements = 0;
                st_log_ms = now;
            }
        }

        // 取出第 3、4 声道（haptics），整理成连续的 2 声道数据
        for (int i = 0; i < UAC_INPUT_FRAMES; i++)
        {
            speaker_src_in[i * 2] = buffer[i * UAC_CHANNELS];
            speaker_src_in[i * 2 + 1] = buffer[i * UAC_CHANNELS + 1];
            haptics_src_in[i * 2] = buffer[i * UAC_CHANNELS + 2];
            haptics_src_in[i * 2 + 1] = buffer[i * UAC_CHANNELS + 3];
        }

        // 48kHz -> 3kHz，杰理硬件 SRC；转换结果在 haptics_src_output 回调里给出
        int h_wlen = src_base_write(haptics_src, haptics_src_in, sizeof(haptics_src_in));
        if (h_wlen != (int)sizeof(haptics_src_in))
        {
            log_error("haptics src write: %d/%d", h_wlen, (int)sizeof(haptics_src_in));
        }
        int h_pret = src_base_push_data_out(haptics_src);
        if (h_pret)
        {
            log_error("haptics src push: %d", h_pret);
        }

        /* 只做收数与累加（memcpy 级工作），重采样搬到编码任务里。
         * 与 BL616 一致：重采样和编码在同一任务内连续执行，中间不会被
         * 高优先级收数任务抢占，消除偶发 max=20ms 从而消除停顿+爆音。*/
        for (int i = 0; i < UAC_INPUT_FRAMES; i++) {
            spk_acc_in[spk_acc_pos * 2 + 0] = speaker_src_in[i * 2 + 0];
            spk_acc_in[spk_acc_pos * 2 + 1] = speaker_src_in[i * 2 + 1];
            if (++spk_acc_pos >= SPK_IN_FRAMES) {
                spk_acc_pos = 0;
                static raw_element raw;   /* 4KB：不能放栈上，audio_src 栈仅 4KB */
                memcpy(raw.data, spk_acc_in, sizeof(raw.data));
                if (queue_count(&spk_raw_queue) >= SPEAKER_PCM_QUEUE_DEPTH) {
                    queue_pop(&spk_raw_queue, NULL);
                    st_drops++;
                    if ((st_drops & 0x0F) == 1) {
                        log_error("spk raw overflow, drops=%u", (unsigned)st_drops);
                    }
                }
                queue_push(&spk_raw_queue, &raw);
                st_elements++;
                /* 1024 帧（=2 个 Opus 帧）一个周期，每周期只 post 一次 */
                static u8 elem_parity;
                elem_parity ^= 1;
                if (elem_parity == 0) {
                    os_sem_post(&opus_sem);
                }
            }
        }
    }
}

/* 麦克风解码任务（核 1，与扬声器编码分开）：opus_decode 需要较大栈，
 * 单独成任务后不再受扬声器是否有数据影响。 */
static void ds5_audio_mic_task(void *priv)
{
    (void)priv;
    while (1) {
        gip_mic_decode();
        os_time_dly(1);      /* 10ms 一次，对应一帧 Opus */
    }
}


/* 主机打开扬声器流：复位编码器与累加器（同 BL616 开流时的 OPUS_RESET_STATE），
 * 避免上一轮残留的状态/尾音混进新流。*/
void ds5_audio_play_open(void)
{
    if (opus_enc) {
        opus_encoder_ctl(opus_enc, OPUS_RESET_STATE);
    }
    spk_acc_pos = 0;
    spk_tail = 0;
    memset(spk_acc_in, 0, sizeof(spk_acc_in));
}

void ds5_audio_speaker_closed(void)
{
    spk_tail = SPK_TAIL_CYCLES;
    os_sem_post(&opus_sem);   /* 唤醒编码任务把静音帧发出去 */
}

static void ds5_audio_opus_task(void* priv)
{
    while (1)
    {
        /* 扬声器编码：麦克风解码已拆到独立的 mic_proc 任务（同在核 1），
         * 这里可以恢复永久等待，空闲时不再空转。 */
        os_sem_set(&opus_sem, 0);
        static raw_element raw_opus;   /* 4KB：放静态区，避免压爆任务栈 */
        if (queue_count(&spk_raw_queue) == 0)
        {
            /* 尾巴帧只由 USB 音频流关闭事件触发（ds5_audio_speaker_closed）。
             * 不能用「队列空」判断：队列是来一帧取一帧的脉冲式，
             * 每个 10ms 间隔都会被误判成停流，导致每帧夹 3 个静音帧。*/
            if (spk_tail) {
                spk_tail--;
                memset(spk_resamp_out, 0, sizeof(spk_resamp_out));
            } else {
                os_sem_pend(&opus_sem, 0);
                continue;
            }
        }
        else if (!queue_pop(&spk_raw_queue, &raw_opus))
        {
            log_error("spk_raw_queue pop failed");
            continue;
        }
        /* 重采样和编码在同一任务内连续完成（BL616 结构）。
         * 声道跟随耳麦：1ch 时先下混再单声道重采样（省带宽，同 BL616）。*/
        const s16 *enc_pcm;
        if (enc_channels == 1) {
            downmix_512_mono(raw_opus.data, spk_mono_in);
            resample_512_480_mono(spk_mono_in, spk_mono_out);
            enc_pcm = spk_mono_out;
        } else {
#if SPK_RESAMPLE
            resample_512_480(raw_opus.data, spk_resamp_out);
#else
            memcpy(spk_resamp_out, raw_opus.data, sizeof(spk_resamp_out));
#endif
            enc_pcm = spk_resamp_out;
        }

        u8 opus_data[SPEAKER_OPUS_SIZE];
        memset(opus_data, 0, sizeof(opus_data));
        u32 enc_t0 = sys_timer_get_ms();
        int encoded_len = opus_encode(opus_enc, enc_pcm, 480, opus_data, SPEAKER_OPUS_SIZE);
        /* 编码超时看门狗（BL616 [WD-OPUS] 的等价实现）：
         * 某一帧耗时 >=15ms 说明本轮被打断/掉期，Opus 内部状态会带着错位继续，
         * 表现为偶发爆音。这里立刻复位编码器，让后续帧从干净状态开始。*/
        if ((u32)(sys_timer_get_ms() - enc_t0) >= ENCODE_TIMEOUT_MS && opus_enc) {
            opus_encoder_ctl(opus_enc, OPUS_RESET_STATE);
        }
        {
            /* 编码耗时统计：每秒一条，用来决定 complexity 还能不能往上提 */
            static u32 enc_n, enc_sum_ms, enc_max_ms;
            u32 dt = sys_timer_get_ms() - enc_t0;
            enc_n++;
            enc_sum_ms += dt;
            if (dt > enc_max_ms) {
                enc_max_ms = dt;
            }
            if (enc_n >= 100) {
#if AUDIO_VERBOSE_LOG
                log_info("enc avg=%uus max=%ums n=%u",
                         (unsigned)(enc_sum_ms * 1000 / enc_n),
                         (unsigned)enc_max_ms, (unsigned)enc_n);
#endif
                enc_n = 0;
                enc_sum_ms = 0;
                enc_max_ms = 0;
            }
        }
        if (encoded_len <= 0 || encoded_len > SPEAKER_OPUS_SIZE)
        {
            log_error("opus encode failed: %d", encoded_len);
            continue;
        }
        /* 对齐 BL616：VBR 短帧必须用 opus_packet_pad() 补成合法 Opus 包，
         * 不能用裸零补尾——解码器会把零当成包头数据，把音频变成噪声
         * （BL616 源码注释：A zero tail ... turns the audio into noise）。*/
        if (encoded_len < SPEAKER_OPUS_SIZE)
        {
            int pad_rc = opus_packet_pad(opus_data, encoded_len, SPEAKER_OPUS_SIZE);
            if (pad_rc != OPUS_OK)
            {
                log_error("opus_packet_pad failed: %d (len=%d)", pad_rc, encoded_len);
                memset(opus_data + encoded_len, 0, SPEAKER_OPUS_SIZE - encoded_len);
            }
        }
        {
            if (!speaker_slot[0].fresh) {
                memcpy(speaker_slot[0].data,opus_data,SPEAKER_OPUS_SIZE);
                speaker_slot[0].fresh = true;
            }else if (!speaker_slot[1].fresh) {
                memcpy(speaker_slot[1].data,opus_data, SPEAKER_OPUS_SIZE);
                speaker_slot[1].fresh = true;
                ds5_bt_audio_send();
            }
        }
    }
}

void ds5_audio_init(void)
{
    if (task_created)
    {
        return;
    }
    /* haptics: 48kHz -> 3kHz，换成杰理硬件 SRC（src_v2）。*/
    haptics_src = src_base_open(HAPTICS_CHANNELS, 48000, 3000, AUDIO_ONLY_RESAMPLE);
    if (!haptics_src)
    {
        log_error("haptics hw src open failed");
    }
    else
    {
        src_base_set_output_handler(haptics_src, NULL, haptics_src_output);
        log_info("haptics hw src opened");
    }

    /* UAC 扬声器本身就是 48000 Hz，与手柄需要的 48 kHz 一致，
     * 不需要重采样（BL616 需要一个 51200->48000 的重采样器，是因为它那边
     * 主机侧跑 51200）。这里直接旁路，避免 6.25% 的音频被白白丢掉。*/
    log_info("speaker: 512->480 sinc resample");
    /* Validate FFT normalization/order and the PI32V2 kernels before codec
       tasks start. Failed or disabled backends keep the software path. */
    opus_pi32v2_init();
    log_info("opus acceleration backends: 0x%x", opus_pi32v2_backends());
    encoder_open(1);   /* 默认无耳麦 -> 1ch（BL616 同） */

    bool queue_created = queue_init(&spk_raw_queue, sizeof(raw_element), SPEAKER_PCM_QUEUE_DEPTH);
    if (!queue_created)
    {
        log_error("pcm queue init failed");
    }

    int sem_err = os_sem_create(&uac_sem, 0);
    if (sem_err)
    {
        log_error("audio semaphore create failed: %d", sem_err);
    }

    int opus_sem_err = os_sem_create(&opus_sem, 0);
    if (opus_sem_err)
    {
        log_error("bt send semaphore create failed: %d", opus_sem_err);
    }

    cbuf_init(&uac_cbuf, uac_buf, sizeof(uac_buf));

    int task_err = task_create(ds5_audio_task, NULL, "audio_src");
    if (task_err)
    {
        log_error("audio task create failed: %d", task_err);
    }

    int opus_task_err = task_create(ds5_audio_opus_task, NULL, "audio_opus");
    if (opus_task_err)
    {
        log_error("bt audio send task create failed: %d", task_err);
    }

    int mic_task_err = task_create(ds5_audio_mic_task, NULL, "mic_proc");
    if (mic_task_err)
    {
        log_error("mic task create failed: %d", mic_task_err);
    }


    if (!haptics_src ||
        !queue_created ||
        sem_err ||
        opus_sem_err ||
        mic_task_err ||
        task_err ||
        opus_task_err ||
        !opus_enc)
    {
        os_sem_del(&uac_sem, OS_DEL_ALWAYS);
        free(spk_raw_queue.data);
        spk_raw_queue.data = NULL;
        if (haptics_src)
        {
            src_base_close(haptics_src);
            haptics_src = NULL;
        }
        opus_enc = NULL;
        return;
    }

    task_created = true;
    log_info("audio task created");
}
