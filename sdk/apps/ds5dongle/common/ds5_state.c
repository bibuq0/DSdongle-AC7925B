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

/* 手柄音量电平标定：实测 BL616 的音量 100 ≈ 本方案的 50，
 * 说明本链路的实际输出电平比 BL616 高约 6 dB（幅度约 2 倍）。
 * 这里按百分比缩放对齐听感；解码/重采样链路本身已核对无增益。*/
#ifndef DS5_VOLUME_SCALE_PCT
#define DS5_VOLUME_SCALE_PCT 100   /* 100 = 不缩放；50 曾尝试对齐 BL616 但实测拉满变小，已回退 */
#endif

void ds5_state_copy_volume_state(u8* buf,u8 len);

static u8 spk_vol = DS5_DEFAULT_SPK_VOL * DS5_VOLUME_SCALE_PCT / 100; // 0-100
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
    /* 0 = auto，不额外提升（对齐 BL616 的 speaker_gain=0）*/
    .SpeakerCompPreGain = 0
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

/* 主机（UAC1）送来的音量值有两种常见格式，这里自适应：
 *   a) 0..100 百分比；
 *   b) 16 位有符号、单位 1/256 dB（0 = 0 dB 最大，负值衰减，-64 dB 视为静音）。
 * 之前只按 (b) 处理，若实际是 (a)，任何 0..255 的值都会被算成 100%，
 * 表现为“电脑调不了音量 / 刷机后一直最大声”。*/
void ds5_state_set_vol_from_uac(int raw)
{
    int vol;

    if (raw >= 0 && raw <= 100) {
        vol = raw;                                  /* 已是百分比 */
    } else {
        int db = ((s16)raw) / 256;                  /* 1/256 dB */
        vol = db + 100;                             /* 对齐 BL616：-100dB→0，0dB→100 */
    }
    if (vol < 0) {
        vol = 0;
    } else if (vol > 127) {
        vol = 127;                                  /* DS 实际只用 0x3d-0x64，上限按 BL616 放 127 */
    }
    vol = vol * DS5_VOLUME_SCALE_PCT / 100;         /* 电平标定：对齐 BL616 听感 */
    spk_vol = (u8)vol;

    {
        u8 buf[63];
        ds5_state_copy_volume_state(buf, sizeof(buf));
        ds5_report_send_state_raw(buf, sizeof(buf));
    }
}

/* 主机静音：给手柄下发 MuteControl（AllowAudioMute + SpeakerMute/HeadphoneMute）*/
void ds5_state_set_mute(u8 muted)
{
    state.AllowAudioMute = 1;
    state.SpeakerMute = muted ? 1 : 0;
    state.HeadphoneMute = muted ? 1 : 0;

    {
        u8 buf[63];
        ds5_state_copy_volume_state(buf, sizeof(buf));
        ds5_report_send_state_raw(buf, sizeof(buf));
    }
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

