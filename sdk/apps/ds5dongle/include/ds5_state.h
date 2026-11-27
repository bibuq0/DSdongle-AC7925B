//
// Created by awalol on 2026/10/6.
//

#ifndef SDK_DS5_STATE_H
#define SDK_DS5_STATE_H

void ds5_state_set_vol(u8 spk,u8 mic);
void ds5_state_get_vol(u8* spk,u8* mic);
void ds5_state_copy_volume_state(u8* buf,u8 len);

void ds5_state_set_vol_from_uac(int raw);   /* 主机音量：自适应 百分比 / 1-256dB */

/* 默认扬声器音量 0-100：连接时下发给手柄。
 * 100 = 手柄最大，与 BL616 的 CFG_DEFAULT_SPEAKER_VOLUME 一致。*/
#ifndef DS5_DEFAULT_SPK_VOL
#define DS5_DEFAULT_SPK_VOL 100
#endif

void ds5_state_set_mute(u8 muted);   /* 主机静音 -> 手柄 MuteControl */

#endif //SDK_DS5_STATE_H
