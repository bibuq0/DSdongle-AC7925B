//
// Created by awalol on 2026/10/6.
//

#define LOG_TAG "[DS5_STATE]"
#define LOG_ERROR_ENABLE
#define LOG_WARN_ENABLE
#define LOG_INFO_ENABLE
#define LOG_DEBUG_ENABLE
#include "debug.h"
#include "ds5_report.h"
#include "ds5_state.h"

#ifndef DS5_DEFAULT_SPK_VOL
#define DS5_DEFAULT_SPK_VOL 60   /* 0-100；100 会把扬声器推到最大，刷机后表现为"极响" */
#endif
static u8 spk_vol = DS5_DEFAULT_SPK_VOL; // 0-100
static u8 mic_vol = 48;  // 0-48（仅记录；默认不覆写手柄麦克风增益）

/* BL616 的做法：flags0 只置 AllowAudioControl(0x80)，flags1 只置 AllowLedColor(0x04)，
 * 音量字段一律不动（尤其不设 AllowMicVolume）。
 * 我们之前把 AllowMicVolume 打开并把 mic_vol 设成 48（0-48 的最大值），
 * 等于持续把手柄麦克风增益拉到最大 -> 灵敏度过高、噪声被放大、手柄自带降噪形同失效。
 * 这里改为：只保留扬声器音量（主机滑块可调），麦克风增益交还手柄自己处理。*/
static SetStateData state = {
    .AllowHeadphoneVolume = true,
    .AllowSpeakerVolume = true,
    .AllowMicVolume = false,
    .SpeakerCompPreGain = 1
};

// spk: 0-100, mic:0-48, ignore: 255
void ds5_state_set_vol(const u8 spk, const u8 mic) {
    if (spk != 255) {
        spk_vol = spk;
    }
    if (mic != 255) {
        mic_vol = mic;
    }
}

/* UAC1 音量值是 16 位有符号、单位 1/256 dB：
 *   0      = 0 dB（最大）
 *   负数   = 衰减（-64 dB 视为静音）
 * 之前把原始值直接塞进 0-100 的字段，导致刷机后音量随机（常常是最大）。*/
void ds5_state_set_vol_from_uac(s16 db256)
{
    int db = (int)db256 / 256;
    int pct;
    if (db >= 0) {
        pct = 100;
    } else if (db <= -64) {
        pct = 0;
    } else {
        pct = 100 + (db * 100) / 64;
    }
    spk_vol = (u8)pct;
}

void ds5_state_get_vol(u8 *spk, u8 *mic) {
    if (spk) {
        *spk = spk_vol;
    }
    if (mic) {
        *mic = mic_vol;
    }
}

void ds5_state_copy_volume_state(u8* buf,u8 len) {
    state.VolumeSpeaker = state.VolumeHeadphones = spk_vol;
    state.VolumeMic = mic_vol;
    memcpy(buf,&state,MIN(len,sizeof(SetStateData)));
}

