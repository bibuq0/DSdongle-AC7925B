//
// Created by awalol on 2026/10/2.
//

#ifndef SDK_DS5_AUDIO_H
#define SDK_DS5_AUDIO_H

void ds5_audio_rx(u8* data, u32 size);
void ds5_audio_init(void);

/* 主机关闭扬声器流：补几个周期的静音帧，避免手柄残留最后一段声音 */
void ds5_audio_speaker_closed(void);

#endif //SDK_DS5_AUDIO_H
