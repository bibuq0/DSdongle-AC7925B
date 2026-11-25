//
// 由 awalol 创建于 2026/9/29。
//

#define LOG_TAG             "[DS5_BT]"
#define LOG_ERROR_ENABLE
#define LOG_WARN_ENABLE
#define LOG_INFO_ENABLE
#define LOG_DEBUG_ENABLE
#include "debug.h"

#include "ds5_bt.h"

#include "bt.h"
#include "ibtstack.h"
#include "timer.h"
#include "ds5_report.h"
#include "usb/device/usb_stack.h"
#include "gip.h"
#include "gip_audio.h"

extern u8 ds5_usb_gip_mode;


/* 通知手柄开启/关闭麦克风流：DS5 0x32 扩展输出，pkt[4]=0x03/0x02。
 * 移植自 BL616 audio.c send_mic_status()，CRC 由 bt_hid_interrupt_send 统一填。 */
void ds5_bt_mic_status(int enable)
{
    u8 pkt[142];
    static u8 mic_seq;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x32;
    pkt[1] = (u8)((mic_seq & 0x0F) << 4);
    mic_seq = (mic_seq + 1) & 0x0F;
    pkt[2] = 0x91;          /* audio tag header */
    pkt[3] = 1;
    pkt[4] = enable ? 0x03 : 0x02;
    bt_hid_interrupt_send(pkt, sizeof(pkt));
    log_info("DS5 mic status -> %d", enable);
}

void ds5_hid_input_report(const u8* packet, u16 size)
{
    /* 诊断：除 78 字节状态包外的其他输入报告（麦克风包等），打印前 30 个 */
    {
        static u32 other_cnt;
        if (size != 78 && other_cnt < 30) {
            other_cnt++;
            log_info("IN rep len=%u id=0x%02x f=0x%02x", (unsigned)size,
                     size > 0 ? packet[0] : 0, size > 1 ? packet[1] : 0);
        }
    }

    /* DS5 在同一报告 ID 下复用两种载荷：flags bit1=1 表示这是麦克风 Opus 帧
     * （数据从 packet+3 开始，典型 71 字节），否则才是手柄状态。 */
    if (size >= 3 && ((packet[1] >> 1) & 1)) {
        if (size > 3) {
            log_info("MIC frame len=%u", (unsigned)(size - 3));
            gip_mic_feed(packet + 3, (u16)(size - 3));
        }
        return;
    }

    (void)packet;
    (void)size;

#ifdef ENBALE_POLLING_RATE_TEST
    static u32 start_ms;
    static u32 packets;
    static bool initialized;
    const u32 log_interval_ms = 1000; // 输出间隔，单位 ms
    u32 now_ms = sys_timer_get_ms();


    if (!initialized)
    {
        initialized = true;
        start_ms = now_ms;
        return; // 首包作为统计窗口起点
    }

    packets++;
    u32 elapsed_ms = now_ms - start_ms;
    if (elapsed_ms >= log_interval_ms)
    {
        u32 rate_x10 = (u32)((u64)packets * 10000U / elapsed_ms);
        log_info("HID Interrupt RX: packets=%u, interval=%u ms, rate=%u.%u Hz",
                 (unsigned int)packets, (unsigned int)elapsed_ms,
                 (unsigned int)(rate_x10 / 10U), (unsigned int)(rate_x10 % 10U));

        // log_debug_hexdump(packet,size);

        start_ms = now_ms;
        packets = 0;
    }
#endif

    if (ds5_usb_gip_mode) {
        /* GIP persona：把 DS5 输入喂给 GIP 编码器（state 从 LX 开始，与 DS5 负载同偏移） */
        gip_set_input(packet + 3, 63);
    } else {
        ds5_report_state_update(packet + 3,63);
    }
}

void ds5_hid_control_data(const u8* packet, u16 size)
{
    /* 在 btstack 任务中执行：接收 ACL 数据期间避免通过串口完整打印数据包。 */

    if (size <= 2) {
        return;
    }

    /* packet[1] 为 report id，具体缓存由 ds5_report.c 统一管理 */
    ds5_report_feature_update(packet[1], (u8 *)(packet + 2), size - 2);

    if (packet[1] == 0x20) {
        if (packet[23] == 0x44) {
            log_info("Connected DSE Controller\n");
        } else {
            printf("Connected DS5 Controller\n");
        }
        usb_start(1,0);
    }
}

static SetStateData init_state = {
    .AllowAudioControl = 1,
    .AllowLedColor = 1,
    .MicSelect = 0,
    .NoiseCancelEnable = 1,
    .AllowLightBrightnessChange = 1,
    .AllowColorLightFadeAnimation = 1,
    .LightFadeAnimation = FadeOut,
    .LightBrightness = Bright,
    // RGB LED: R, G, B (Nijika Color!)✨
    .LedRed = 0xff,
    .LedGreen = 0xd7,
    .LedBlue = 0x00,
};

void ds5_on_connected(void)
{
    bt_hid_control_get(0x05);
    bt_hid_control_get(0x09);
    bt_hid_control_get(0x20);
    bt_hid_control_get(0x22);
    ds5_report_send_state(&init_state);
}

void ds5_on_disconnected(void)
{
    usb_pause(1);
}
