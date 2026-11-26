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
#define SPEAKER_PCM_QUEUE_DEPTH 2

/* 扬声器关闭后补发的静音周期数（与 BL616 一致） */
#define SPK_TAIL_CYCLES 3
static u8 spk_tail;
static u8 spk_running;   /* 扬声器是否有数据在流（用于只在停止瞬间补尾巴） */

#define HAPTICS_GAIN 2.0f

#define PACKET_MODE 2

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
static u32 st_log_ms;

static void* haptics_src;
static s16 haptics_src_in[UAC_INPUT_FRAMES * HAPTICS_CHANNELS];
static s8 haptics_buf[HAPTICS_BUF_SIZE];
static u8 haptics_buf_pos;
static u32 haptics_src_out_cnt;

static void* speaker_src;
static s16 speaker_src_in[UAC_INPUT_FRAMES * HAPTICS_CHANNELS];
// SRC
static s16 speaker_buf[SPEAKER_BUF_SIZE];
static u16 speaker_buf_pos;
static u32 speaker_src_out_cnt;
static OpusEncoder *opus_enc;
static queue_t spk_pcm_queue;
typedef struct
{
    s16 data[SPEAKER_BUF_SIZE];
} pcm_element;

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
    if (!haptics_slot[1].fresh || !speaker_slot[1].fresh)
    {
        return;
    }
    haptics_slot[0].fresh = false;
    haptics_slot[1].fresh = false;
    speaker_slot[0].fresh = false;
    speaker_slot[1].fresh = false;
    switch (PACKET_MODE) {
        case 1: {
            ds5_report_send_state_speaker_haptics(speaker_slot[1].data, haptics_slot[1].data);
            break;
        }
        case 2: {
            ds5_report_send_double_speaker_haptics(
                speaker_slot[0].data,
                speaker_slot[1].data,
                haptics_slot[0].data,
                haptics_slot[1].data
                );
            break;
        }
    }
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

static int speaker_src_output(void* priv, void* data, int len)
{
    s16* pcm = (s16*)data;
    int samples = len / sizeof(s16); // 交织的 2 声道
    st_src_frames += (u32)(samples / 2);

    if (speaker_src_out_cnt < 4)
    {
        speaker_src_out_cnt++;
        log_info("speaker src out: %d bytes", len);
    }

    for (int i = 0; i < samples; i++)
    {
        speaker_buf[speaker_buf_pos++] = pcm[i];

        if (speaker_buf_pos == SPEAKER_BUF_SIZE)
        {
            speaker_buf_pos = 0;
            pcm_element element;
            memcpy(element.data,speaker_buf,SPEAKER_BUF_SIZE * sizeof(s16));
            if (queue_count(&spk_pcm_queue) == SPEAKER_PCM_QUEUE_DEPTH)
            {
                queue_pop(&spk_pcm_queue, NULL);
            }
            queue_push(&spk_pcm_queue, &element);
            st_elements++;
            os_sem_post(&opus_sem);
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
                log_info("RX %u B/s in %u fr/s src %u fr/s elem %u/s",
                         (unsigned)(st_rx_bytes * 1000 / dt),
                         (unsigned)(st_in_frames * 1000 / dt),
                         (unsigned)(st_src_frames * 1000 / dt),
                         (unsigned)(st_elements * 1000 / dt));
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

        // 51.2KHz -> 48KHz
        int s_wlen = src_base_write(speaker_src, speaker_src_in, sizeof(speaker_src_in));
        if (s_wlen != (int)sizeof(speaker_src_in))
        {
            log_error("speaker src write: %d/%d", s_wlen, (int)sizeof(speaker_src_in));
        }
        int s_pret = src_base_push_data_out(speaker_src);
        if (s_pret)
        {
            log_error("speaker src push: %d", s_pret);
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

static void ds5_audio_opus_task(void* priv)
{
    while (1)
    {
        /* 扬声器编码：麦克风解码已拆到独立的 mic_proc 任务（同在核 1），
         * 这里可以恢复永久等待，空闲时不再空转。 */
        os_sem_set(&opus_sem, 0);
        pcm_element element;
        if (queue_count(&spk_pcm_queue) == 0)
        {
            /* 扬声器刚从"有数据"变成"没数据"：补 SPK_TAIL_CYCLES 个静音帧，
             * 之后真正停止。注意 spk_tail 只在这次状态切换时置位，
             * 不能每个真实帧都重置，否则会「1 真 + 3 静音」交替 -> 声音被切断。*/
            if (spk_running) {
                spk_running = 0;
                spk_tail = SPK_TAIL_CYCLES;
            }
            if (spk_tail) {
                spk_tail--;
                memset(element.data, 0, sizeof(element.data));
            } else {
                os_sem_pend(&opus_sem, 0);
                continue;
            }
        }
        else if (!queue_pop(&spk_pcm_queue, &element))
        {
            log_error("spk_pcm_queue pop failed");
            continue;
        }
        else
        {
            /* 有真实数据在流：只标记状态，不重置尾巴计数 */
            spk_running = 1;
        }

        u8 opus_data[SPEAKER_OPUS_SIZE];
        memset(opus_data, 0, sizeof(opus_data));
        u32 enc_t0 = sys_timer_get_ms();
        int encoded_len = opus_encode(opus_enc,element.data,480,opus_data,SPEAKER_OPUS_SIZE);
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
                log_info("enc avg=%uus max=%ums n=%u",
                         (unsigned)(enc_sum_ms * 1000 / enc_n),
                         (unsigned)enc_max_ms, (unsigned)enc_n);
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
        /* VBR 输出长度可变，0x39 的 Opus 槽位固定 200 字节 -> 尾部补零（同 BL616） */
        if (encoded_len < SPEAKER_OPUS_SIZE)
        {
            memset(opus_data + encoded_len, 0, SPEAKER_OPUS_SIZE - encoded_len);
        }
        if (PACKET_MODE == 1)
        {
            memcpy(speaker_slot[1].data,opus_data,SPEAKER_OPUS_SIZE);
            speaker_slot[1].fresh = true;
            ds5_bt_audio_send();
        }
        if (PACKET_MODE == 2){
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

    speaker_src = src_base_open(SPEAKER_CHANNELS, 51200, 48000, AUDIO_ONLY_RESAMPLE);
    if (!speaker_src)
    {
        log_error("speaker hw src open failed");
    }else
    {
        src_base_set_output_handler(speaker_src, NULL, speaker_src_output);
        log_info("speaker hw src opened");
    }
    /* Validate FFT normalization/order and the PI32V2 kernels before codec
       tasks start. Failed or disabled backends keep the software path. */
    opus_pi32v2_init();
    log_info("opus acceleration backends: 0x%x", opus_pi32v2_backends());
    int opus_err = 0;
    opus_enc = opus_encoder_create(48000,2,OPUS_APPLICATION_RESTRICTED_CELT,&opus_err);
    if (opus_err != 0)
    {
        log_error("opus encoder create failed: %d", opus_err);
    }
    /* 参数与 BL616 参考实现保持一致（128k VBR / complexity 0 / 关闭预测 /
     * 带宽上限 24kHz），否则码流占用和手柄侧解码负载都和参考不同。 */
    opus_encoder_ctl(opus_enc,OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
    opus_encoder_ctl(opus_enc,OPUS_SET_BITRATE(160000));                          /* 160kbps CBR，正好填满 0x39 的 200B/10ms 槽位 */
    opus_encoder_ctl(opus_enc,OPUS_SET_VBR(0));                             /* CBR */
    opus_encoder_ctl(opus_enc,OPUS_SET_COMPLEXITY(0));  /* BL616 原值：实测 complexity 5 要 5.6~6ms/10ms 帧，会掉帧 */
    opus_encoder_ctl(opus_enc,OPUS_SET_PREDICTION_DISABLED(1));
    opus_encoder_ctl(opus_enc,OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND)); /* 全带宽，不做 24kHz 限制 */

    bool queue_created = queue_init(&spk_pcm_queue, sizeof(pcm_element), SPEAKER_PCM_QUEUE_DEPTH);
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
        !speaker_src ||
        !queue_created ||
        sem_err ||
        opus_sem_err ||
        mic_task_err ||
        task_err ||
        opus_task_err ||
        opus_err)
    {
        os_sem_del(&uac_sem, OS_DEL_ALWAYS);
        free(spk_pcm_queue.data);
        spk_pcm_queue.data = NULL;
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
