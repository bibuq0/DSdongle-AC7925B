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
#define GIP_ISO_EP_IN       0x81    /* EP1 IN，避开 GIP 中断用的 EP2 IN(0x82) */
#define GIP_ISO_OUT_MPS     228
#define GIP_ISO_IN_MPS      64
#define GIP_ISO_INTERVAL    1
#define GIP_ISO_OUT_PKT     198     /* 6 + 192 */
#define GIP_ISO_IN_PKT      54      /* 6 + 48 */

/* 接口 1 的 SET_INTERFACE：alt=1 打开 ISO，alt=0 关闭 */
void gip_audio_set_alt(struct usb_device_t *usb_device, u32 alt);

/* 供调用方把 48kHz 立体声扩成 4ch（ch2/ch3=0）后喂 ds5_audio */
void gip_audio_pcm_out(const s16 *lr, u32 frames);

#endif
