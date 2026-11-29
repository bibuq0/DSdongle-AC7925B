//
// Created by awalol on 2026/10/2.
//

#ifndef SDK_DS5_AUDIO_H
#define SDK_DS5_AUDIO_H

void ds5_audio_rx(u8* data, u32 size);
void ds5_audio_init(void);

/* 切模式期间挂起/恢复 DS 音频管线 */
void ds5_audio_set_suspended(u8 on);

/* 主机关闭扬声器流：补几个周期的静音帧，避免手柄残留最后一段声音 */
void ds5_audio_speaker_closed(void);

/* 主机打开扬声器流：复位 Opus 编码器与累加器 */
void ds5_audio_play_open(void);

/* 耳麦插拔：编码器在 1ch/2ch 之间切换（BL616 语义）*/
void ds5_audio_set_headset(u8 plugged);

#endif //SDK_DS5_AUDIO_H
