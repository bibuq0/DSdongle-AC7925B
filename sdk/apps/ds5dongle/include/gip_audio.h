#ifndef GIP_AUDIO_H
#define GIP_AUDIO_H

#include "typedef.h"

/* GIP 厂商 ISO 音频（移植自 BL616 usb_gamepad.c 的 minimal GIP + XBOX_GIP_ISO_AUDIO）
 *
 * 接口 1：alt 0 空；alt 1 带一对 ISO 端点
 *   ISO OUT 0x03  MPS 228  实际每包 198B = 6B 头 + 192B 48kHz 立体声 s16le
 *   ISO IN  0x82  MPS 64   实际每包 54B  = 6B 头 + 48B 24kHz 单声道
 */

#define GIP_ISO_EP_OUT      0x03
#define GIP_ISO_EP_IN       0x83    /* EP3 IN：与 SDK 的 MIC_ISO_EP_IN 一致；0x81 的内部状态未初始化，iso_write 会 div0 */
#define GIP_ISO_OUT_MPS     228
#define GIP_ISO_IN_MPS      64
#define GIP_ISO_INTERVAL    1
#define GIP_ISO_OUT_PKT     198     /* 6 + 192 */
#define GIP_ISO_IN_PKT      54      /* 6 + 48 */

/* 接口 1 的 SET_INTERFACE：alt=1 打开 ISO，alt=0 关闭 */
void gip_audio_set_alt(struct usb_device_t *usb_device, u32 alt);

/* 供调用方把 48kHz 立体声扩成 4ch（ch2/ch3=0）后喂 ds5_audio */
void gip_audio_pcm_out(const s16 *lr, u32 frames);

/* 麦克风：DS5 蓝牙 0x31 的 Opus 帧解码后，把 48kHz 单声道 PCM 写进 ring。
 * GIP IN 包会按 2 倍抽取成 24kHz 后发送。 */
void gip_mic_write(const s16 *samples, u32 count);

/* 蓝牙侧：DS5 0x31 报告里的麦克风 Opus 帧（71B）解码成 48kHz 单声道后写入 ring */
void gip_mic_feed(const u8 *data, u16 len);

/* 定时器任务上下文调用：从队列取一帧解码（不能在 BT 回调里直接解码，会栈溢出） */
void gip_mic_decode(void);
void gip_mic_reset(void);

/* ISO alt1 是否打开（音频流活跃） */
u8 gip_audio_alt1_active(void);

/* 切模式前强制关闭 ISO（不依赖主机 SET_INTERFACE） */
void gip_audio_force_close(void);

/* 已发送的 GIP ISO IN（麦克风）包数 */
u32 gip_audio_in_pkts(void);

/* ISO IN 因取不到麦克风数据而发静音的累计次数（诊断用） */
u32 gip_audio_mic_under(void);

/* 取 48kHz 单声道麦克风采样（UAC1 麦克风 TX 用），返回实际取得的点数 */
u32 gip_mic_take_48k(s16 *out, u32 n);

#endif
