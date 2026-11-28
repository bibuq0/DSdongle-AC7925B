/*
 * Xbox One / Series Game Input Protocol (GIP) device engine.
 *
 * 移植自 ds5dongle-bl616-master/src/gip.c（BL616 + FreeRTOS 版本），
 * 目标环境为杰理 AC7925B SDK（uCOS + 裸机回调）。
 *
 * 协议来源说明（保留自源工程）：报文格式与握手流程来自两个 MIT 许可的设备端
 * 实现（GP2040-CE `drivers/xbone`、joypad-os `tud_xbone`），并与 Linux 主机
 * 驱动（xpad.c / xone，GPL-2.0，仅作只读参考，未复制代码）交叉核对。
 *
 * 线程/中断约定（与源工程一致）：
 *   除 gip_on_out() 在 USB OUT 中断里只做拷贝 + 置位外，其余函数都在任务
 *   （主循环）上下文调用；所有日志与打包都发生在 gip_tick() 里。
 *
 * 本移植去掉了 FreeRTOS / BL616 专有依赖：
 *   - 时间由 gip_tick(now_ms) / gip_set_time(ms) 提供；
 *   - 发送使用调用方注入的 gip_send_fn_t；
 *   - 日志改用杰理 log_info / log_error；
 *   - OTP 芯片 ID、电量、配置表、音量等应用侧数据改为可选注入 / 本地保存；
 *   - 临界区改用杰理 local_irq_save / local_irq_restore（仅包住环形缓冲快照）。
 */
#include "gip.h"

#include <string.h>

#define LOG_TAG "[GIP]"
#define LOG_ERROR_ENABLE
#define LOG_INFO_ENABLE
/* log_debug 默认编译为空（源工程 LOG_DBG 语义）：需要协议细节时打开。 */
/* #define LOG_DEBUG_ENABLE */
#include "debug.h"
#include "asm/irq.h"

/* ---- GIP commands ------------------------------------------------------ */
#define GIP_ACK          0x01
#define GIP_ANNOUNCE     0x02
#define GIP_KEEPALIVE    0x03
#define GIP_DEV_DESC     0x04
#define GIP_POWER_MODE   0x05
#define GIP_AUTH         0x06
#define GIP_VIRTUAL_KEY  0x07
#define GIP_AUDIO_CTRL   0x08
#define GIP_AUD_FORMAT   0x02   /* xone GIP_AUD_CTRL_FORMAT: subcmd+in+out */
#define GIP_AUD_VOLUME   0x03   /* xone GIP_AUD_CTRL_VOLUME */
#define GIP_AUD_UNMUTED  0x04
#define GIP_PWR_ON       0x00
#define GIP_RUMBLE       0x09
#define GIP_WAKEUP       0x0A
#define GIP_FINAL_AUTH   0x1E
#define GIP_HID_REPORT   0x0B
#define GIP_INPUT        0x20

/* ---- option bits (xone bus/protocol.c enum gip_option) ----------------- */
#define GIP_OPT_ACK       0x10
#define GIP_OPT_INTERNAL  0x20
#define GIP_OPT_CHUNK_S   0x40
#define GIP_OPT_CHUNK     0x80
#define GIP_CID_MASK      0x0F
#define GIP_CID_GAMEPAD   0x00
#define GIP_CID_HEADSET   0x01
#define GIP_CID_CFG       0x02
#define GIP_NCLIENT       3
#define GIP_HS_PID_LO     0x83
#define GIP_HS_PID_HI     0x0B
/* Chatpad announce PID xboxgip already knows (H42 uses 0B84 for a HID
 * child).  0B90 was invented and Windows stubbed it as UP:0001_U:0000.
 * 3.21.166: cid=2 identify is the captured H42 0B84 Chatpad blob. */
#define GIP_CFG_PID_LO    0x84
#define GIP_CFG_PID_HI    0x0B

/* Data bytes per chunk: 58 + a 6-byte header = one full 64-byte endpoint. */
#define GIP_CHUNK_DATA    0x3A

/* Timings (ms), from the reference implementations. */
#define GIP_ANNOUNCE_DELAY   500
#define GIP_ANNOUNCE_REPEAT  1000
#define GIP_HS_ANNOUNCE_RETRY_MS  20
#define GIP_KEEPALIVE_MS     15000

/*
 * Control-packet priority.
 *
 * The input-report stream is written from the endpoint-completion path in the
 * USB glue and re-arms itself immediately, so it keeps the IN endpoint busy
 * essentially all the time.  The announce / descriptor chunks / keepalive are
 * sent from gip_tick() in task context over the SAME endpoint -- without this
 * flag the stream starves them and the host never hears the announce
 * (observed on 3.21.53 FS vs 3.21.54 HS logs: the announce only went out when
 * input was gated off).  While this is set, the input path yields so
 * gip_tick() gets a free slot.
 */
static volatile bool ctl_wanted;

uint8_t gip_control_pending(void)
{
    return ctl_wanted ? 1 : 0;
}

/* ---- Device descriptor the host asks for (GIP cmd 0x04) ----------------
 * 202 opaque bytes: interface GUIDs (incl. "Windows.Xbox.Input.Gamepad")
 * plus the input/output command tables.  Taken verbatim from GP2040-CE
 * (`xboxOneDescriptor`, MIT) and identical in joypad-os. */
/* Real Xbox Series controller GIP device descriptor (236 B, captured from USB
 * on 2026-09-28) plus the three interface GUIDs xboxgip.sys knows about but the
 * real pad does not declare.  Slots 0 and 5 of the original list are GUIDs the
 * driver does NOT know, so they are reused; the third candidate is appended.
 * Only the GUID count and the total-length field were updated (no header offset
 * points past the GUID list). */
/* Real Xbox Series controller GIP device descriptor (236 B, captured from USB
 * on 2026-09-28) with the three interface GUIDs xboxgip.sys knows but the real
 * pad does not declare, APPENDED after the six real ones (count 9).
 *
 * Header field @16 is the offset of the LAST GUID: the driver derives the list
 * start as  @16 - 16*(count-1).  It was left at the real value 173 in 3.21.68
 * (count 7) so the driver computed 77 -- inside the interface-name string -- and
 * read a garbage GUID list.  Now: last GUID 93+8*16=221, total 92+1+144+47=284. */
/* Real Xbox Series controller GIP device descriptor (236 B), with real slot 4
 * swapped from 87F2E56B-... (believed Microsoft.Xbox.Input.OnlineDevAuth) to
 * 9EBD00A3-... (believed Microsoft.Xbox.Input.IDevAuthPCOutOut).
 *
 * 3.21.71 APPENDED the three candidate GUIDs (count 9): the driver then
 * re-requested the descriptor 4 times and still created no child -- extra
 * "function" GUIDs it cannot pair with data.  Here the shape is byte-for-byte
 * the real one (count 6, @16=173, total 236), only the auth interface is
 * replaced by its PC opt-out counterpart. */
/* Real Xbox Series controller GIP device descriptor (236 B, captured from USB
 * on 2026-09-28) with the three interface GUIDs xboxgip.sys knows but the real
 * pad does not declare, APPENDED after the six real ones (count 9).
 *
 * Header field @16 is the offset of the LAST GUID: the driver derives the list
 * start as  @16 - 16*(count-1).  It was left at the real value 173 in 3.21.68
 * (count 7) so the driver computed 77 -- inside the interface-name string -- and
 * read a garbage GUID list.  Now: last GUID 93+8*16=221, total 92+1+144+47=284. */
/* GIP identify payload (cmd 0x04).
 *
 * Experiment A (3.21.74): SINGLE variable change vs 3.21.73 -- the interface
 * GUID list.  A third-party BL616 receiver that Windows accepts without the
 * DevAuth challenge declares exactly four GUIDs, using 7A34CE77-7DE2-45C6-
 * 8CA4-0042C08BD94A where the GP2040-CE descriptor (which Windows DOES
 * challenge) uses ECDDD2FE-D387-4294-BD96-1A712E3DC77D.  Everything else
 * here (head, capability lists, command table, firmware 5.9) is unchanged
 * so that only the GUID set moves.  count 4, last GUID at 93+3*16=141,
 * total 92+1+64+47=204.  Validate with .tools/check-gip-ident.py */
static const uint8_t gip_device_desc[] = {
    0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xcc, 0x00, 0x8d, 0x00, 0x16, 0x00, 0x1b, 0x00, 0x1c, 0x00,
    0x26, 0x00, 0x2f, 0x00, 0x4c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x01, 0x05, 0x00, 0x09, 0x00, 0x00, 0x09, 0x01, 0x02, 0x03,
    0x04, 0x06, 0x07, 0x0c, 0x0d, 0x1e, 0x08, 0x01, 0x04, 0x05, 0x06, 0x0a,
    0x0c, 0x0d, 0x1e, 0x01, 0x1a, 0x00, 0x57, 0x69, 0x6e, 0x64, 0x6f, 0x77,
    0x73, 0x2e, 0x58, 0x62, 0x6f, 0x78, 0x2e, 0x49, 0x6e, 0x70, 0x75, 0x74,
    0x2e, 0x47, 0x61, 0x6d, 0x65, 0x70, 0x61, 0x64, 0x04, 0x56, 0xff, 0x76,
    0x97, 0xfd, 0x9b, 0x81, 0x45, 0xad, 0x45, 0xb6, 0x45, 0xbb, 0xa5, 0x26,
    0xd6, 0x2c, 0x40, 0x2e, 0x08, 0xdf, 0x07, 0xe1, 0x45, 0xa5, 0xab, 0xa3,
    0x12, 0x7a, 0xf1, 0x97, 0xb5, 0xe7, 0x1f, 0xf3, 0xb8, 0x86, 0x73, 0xe9,
    0x40, 0xa9, 0xf8, 0x2f, 0x21, 0x26, 0x3a, 0xcf, 0xb7, 0x77, 0xce, 0x34,
    0x7a, 0xe2, 0x7d, 0xc6, 0x45, 0x8c, 0xa4, 0x00, 0x42, 0xc0, 0x8b, 0xd9,
    0x4a, 0x02, 0x17, 0x00, 0x20, 0x2c, 0x00, 0x01, 0x00, 0x10, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x17, 0x00, 0x09, 0x3c, 0x00, 0x01, 0x00, 0x08, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* Headset identify (cmd 0x04, client 1).  Same layout as the gamepad blob:
 * firmware 5.9, the four PC opt-out GUIDs, command table left in place so
 * the parser stays happy.  Differences: class string
 * Windows.Xbox.Input.Headset (same length as Gamepad) and audio_formats
 * count=1 / 0x09,0x10 (24 kHz mono capture / 48 kHz stereo render) --
 * MS-GIPUSB codes run rate x channels: 0x05 16k/1, 0x06 16k/2, 0x09 24k/1,
 * 0x0F 48k/1, 0x10 48k/2.  24k/1 = 48 B/ms, H42's capture size and xone's
 * headset pair.  Validate with check-gip-ident.py. */
static const uint8_t gip_headset_desc[] = {
    0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xce, 0x00, 0x8f, 0x00, 0x16, 0x00, 0x1b, 0x00, 0x1e, 0x00,
    0x28, 0x00, 0x31, 0x00, 0x4e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x01, 0x05, 0x00, 0x09, 0x00, 0x01, 0x09, 0x10, 0x09, 0x01,
    0x02, 0x03, 0x04, 0x06, 0x07, 0x0c, 0x0d, 0x1e, 0x08, 0x01, 0x04, 0x05,
    0x06, 0x0a, 0x0c, 0x0d, 0x1e, 0x01, 0x1a, 0x00, 0x57, 0x69, 0x6e, 0x64,
    0x6f, 0x77, 0x73, 0x2e, 0x58, 0x62, 0x6f, 0x78, 0x2e, 0x49, 0x6e, 0x70,
    0x75, 0x74, 0x2e, 0x48, 0x65, 0x61, 0x64, 0x73, 0x65, 0x74, 0x04, 0x56,
    0xff, 0x76, 0x97, 0xfd, 0x9b, 0x81, 0x45, 0xad, 0x45, 0xb6, 0x45, 0xbb,
    0xa5, 0x26, 0xd6, 0x2c, 0x40, 0x2e, 0x08, 0xdf, 0x07, 0xe1, 0x45, 0xa5,
    0xab, 0xa3, 0x12, 0x7a, 0xf1, 0x97, 0xb5, 0xe7, 0x1f, 0xf3, 0xb8, 0x86,
    0x73, 0xe9, 0x40, 0xa9, 0xf8, 0x2f, 0x21, 0x26, 0x3a, 0xcf, 0xb7, 0x77,
    0xce, 0x34, 0x7a, 0xe2, 0x7d, 0xc6, 0x45, 0x8c, 0xa4, 0x00, 0x42, 0xc0,
    0x8b, 0xd9, 0x4a, 0x02, 0x17, 0x00, 0x20, 0x2c, 0x00, 0x01, 0x00, 0x10,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x17, 0x00, 0x09, 0x3c, 0x00, 0x01, 0x00, 0x08, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00,
};

/* Extra GIP client (cid=2): H42 0B84 Chatpad envelope (166/167) plus a
 * 4-byte Output item so host->device can travel as GIP 0x0B.  H42's
 * capture never mapped Feature SET/GET to 0x0B (only Input IN on mouse
 * cids).  168's feature framing therefore never appeared on the wire.
 * Chatpad class / GUIDs / fw 1.1 stay; report is still FF60/61 with
 * 8-byte Input 0x62, Output 0x64, Feature 0x63, no report IDs.
 * 159 B.  Validate with check-gip-ident.py. */
static const uint8_t gip_cfg_desc[] = {
    0x10, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x9f, 0x00, 0x8e, 0x00, 0x16, 0x00, 0x1b, 0x00, 0x1c, 0x00,
    0x23, 0x00, 0x29, 0x00, 0x46, 0x00, 0x67, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x01, 0x01, 0x00, 0x01, 0x00, 0x00, 0x06, 0x01, 0x02, 0x03,
    0x04, 0x06, 0x0b, 0x05, 0x01, 0x04, 0x05, 0x06, 0x0b, 0x01, 0x1a, 0x00,
    0x57, 0x69, 0x6e, 0x64, 0x6f, 0x77, 0x73, 0x2e, 0x58, 0x62, 0x6f, 0x78,
    0x2e, 0x49, 0x6e, 0x70, 0x75, 0x74, 0x2e, 0x43, 0x68, 0x61, 0x74, 0x70,
    0x61, 0x64, 0x02, 0x56, 0xff, 0x76, 0x97, 0xfd, 0x9b, 0x81, 0x45, 0xad,
    0x45, 0xb6, 0x45, 0xbb, 0xa5, 0x26, 0xd6, 0x77, 0xce, 0x34, 0x7a, 0xe2,
    0x7d, 0xc6, 0x45, 0x8c, 0xa4, 0x00, 0x42, 0xc0, 0x8b, 0xd9, 0x4a, 0x26,
    0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x1d, 0x00, 0x06, 0x60, 0xff,
    0x09, 0x61, 0xa1, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95,
    0x08, 0x09, 0x62, 0x81, 0x02, 0x09, 0x64, 0x91, 0x02, 0x09, 0x63, 0xb1,
    0x02, 0xc0, 0x00,
};

/* Announce payload (GIP cmd 0x02).  Bytes 0..7 are the 8-byte deviceId.
 * A real Series pad is stable (capture: 7e ed 8d 88 15 16 00 00).  GP2040 /
 * joypad-os overlay millis() on bytes 3..5 as a fake unique id; xboxgip then
 * keys 0B83/0B84 child PDOs on that field, so every USB re-enum left a ghost
 * "Xbox Controller".  3.22.30 overlays chipid[0..2] once instead.  Prefix
 * 7e ed 8d and the rest of the body stay aligned with the real-pad identify
 * (version 5.9 / build 0x0A95) from 3.21.73.
 *
 * Bytes 8..11 are the device's own vendor/product id: we report the same
 * 045E:0B12 that our USB descriptors claim (a real controller is consistent
 * here, and the driver has a GipConn_WaitingAllowList state).
 * 本移植里 bytes 3..5 来自 gip_set_uid()（默认 0xFF,0xFF,0xFF）。 */
static const uint8_t gip_announce[] = {
    0x7e, 0xed, 0x8d, 0xff, 0xff, 0xff, 0x00, 0x00,
    0x5e, 0x04, 0x12, 0x0b, 0x05, 0x00, 0x09, 0x00,
    0x95, 0x0a, 0x00, 0x00, 0x08, 0x04, 0x01, 0x00,
    0x01, 0x00, 0x01, 0x00,
};

/* cid=2 announce: H42 0B84 capture (USBPcap 2026-10-07).  Firmware 1.0 +
 * tail 01 00 01 00... -- 166 kept the pad 5.9 announce against the copied
 * 1.1 identify and the host re-requested cid=2 four times (same class of
 * mismatch 3.21.73 already documented).  Bytes 3..5 get the same stable
 * chipid overlay as the gamepad announce. */
static const uint8_t gip_cfg_announce[] = {
    0xd2, 0x76, 0x7c, 0xda, 0xfc, 0x01, 0x00, 0x00,
    0x5e, 0x04, 0x84, 0x0b, 0x01, 0x00, 0x01, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00,
    0x01, 0x00, 0x01, 0x00,
};

/* ---- state ------------------------------------------------------------- */
static gip_send_fn_t   send_fn;
static gip_output_cb_t out_cb;
static gip_cfg_build_fn_t cfg_build_fn;
static gip_cfg_cmd_fn_t   cfg_cmd_fn;

static bool     configured;
static bool     announced;
static bool     powered;
static uint8_t  last_batt_status;
static bool     hs_announced;
static bool     hs_host_talked;
static bool     hs_status_sent;
static bool     hs_vol_sent;
static bool     hs_fmt_ok;
static bool     hs_on;
static uint16_t hs_render_pcm = 192;
static uint8_t  hs_volume = 100;     /* 本地保存的主机音量（0~100） */
static uint8_t  hs_muted;            /* 本地保存的静音状态 */
static bool     cfg_announced;
static bool     cfg_host_talked;
static bool     cfg_ident_done;
static bool     cfg_hid_seen;
static bool     cfg_hello_sent;
static bool     cfg_hid_logged;
static uint32_t t_last_cfg_hello_ms;
#define GIP_CFG_HELLO_OP  0xA5
static bool     guide_down;      /* last PS-button level we reported */
static bool     guide_edge;      /* level to emit a 0x07 packet for */
static bool     guide_edge_valid;

static uint8_t  seq_in  = 1;     /* input reports (produced in task context)  */

static uint8_t  seq_ctl[GIP_NCLIENT] = { 1, 1, 1 };

static uint32_t t_configured_ms;
static uint32_t t_last_keepalive_ms;
static uint32_t t_last_announce_ms;
static uint32_t t_last_hs_announce_ms;
static uint32_t t_last_cfg_announce_ms;

/* announce deviceId bytes 3..5: 唯一 ID，默认保持真实抓包的 0xFF,0xFF,0xFF，
 * 由 gip_set_uid() 覆盖（源工程用芯片 ID）。不随 USB reset 清除。 */
static uint8_t announce_uid[3] = { 0xFF, 0xFF, 0xFF };

/* HID 隧道（cid=2）默认关闭；打开前必须先注入 build/cmd 钩子。 */
static bool hid_tunnel_enabled;

/* 震动策略：1 = H42/默认档（调度 + 掩码门控），0 = Custom 档（立即转发）。 */
static bool ffb_h42 = true;

/* 电量（源工程读 DS5 协议栈；这里由 gip_set_battery() 注入）。 */
static uint8_t batt_pct = GIP_BATT_LEVEL_UNKNOWN;
static uint8_t batt_state;

/* Set once the host has sent us any GIP command: after that the *gamepad*
 * announce is not repeated.  Headset announce is independent. */
static bool host_talked;

/* descriptor transfer (one chunk per tick so the endpoint drains in between).
 * Only one identify can be in flight: a second 0x04 is queued (headset vs
 * cfg raced in 3.21.161). */
static bool     desc_active;
static uint16_t desc_off;
static uint8_t  desc_cid;
static const uint8_t *desc_blob;
static uint16_t desc_len;
#define DESC_QMAX 2
static uint8_t  desc_q[DESC_QMAX];
static uint8_t  desc_qn;

static uint8_t  hid_pend[48];
static uint8_t  hid_pend_n;

/*
 * 8-byte unnumbered HID feature (H42 0B84: usage 0x63).  Windows will not
 * carry 0xF6-0xF9 / 0xFB report IDs.  Slot:
 *   [0] op  (0xF6/0xFB write / 0xF7 0xF8 0xF9 0xFB read)
 *   [1] offset into the reconstituted report (including the report-id byte
 *       for reads; excluding it for writes -- payload starts at cmd)
 *   [2] n=0 GET at offset, n=1..5 SET copy from [3]
 *   [3..7] up to 5 payload bytes
 * A GET_FEATURE of all zeros repeats the last 8-byte reply.
 */
#define GIPCFG_SLOT  8
#define GIPCFG_DATA  5
#define GIPCFG_PUT_MAX 104
#define GIPCFG_WIN_MAX 104
static uint8_t cfg_win[GIPCFG_WIN_MAX];
static uint8_t cfg_win_len;
static uint8_t cfg_win_op;
static uint8_t cfg_put[GIPCFG_PUT_MAX];
static uint8_t cfg_put_len;
static uint8_t cfg_put_op;
static uint8_t cfg_slot[GIPCFG_SLOT];
static bool    cfg_slot_valid;

/* Control replies that lost the IN endpoint (audio FORMAT echo, ACK). */
#define GIP_PEND_MAX 3
static uint8_t pend_pkt[GIP_PEND_MAX][32];
static uint8_t pend_len[GIP_PEND_MAX];
static uint8_t pend_n;

/* 输入状态缓存（gip_set_input） */
static uint8_t input_state[GIP_INPUT_STATE_MAX];
static uint8_t input_state_len;
static bool    input_state_valid;

static uint8_t next_seq(uint8_t cid)
{
    uint8_t *s;
    uint8_t cur;

    if (cid >= GIP_NCLIENT)
        cid = 0;
    s = &seq_ctl[cid];
    cur = *s;
    (*s)++;
    if (!*s) *s = 1;
    return cur;
}

/* OUT packet ring, filled by the ISR and drained in gip_tick().
 * 3.22.47: was a single-slot mailbox.  gip_tick() only runs once per main
 * loop, while the app's 0xF6 config SET arrives as 7 slots 4 ms apart -- the
 * mailbox kept only the newest one, so under load a chunk was overwritten,
 * the SET never reached 33 bytes and was silently discarded (then "save"
 * wrote the old config to flash).
 * 单生产者（ISR 写 head）/ 单消费者（gip_tick 写 tail）环形缓冲。 */
#define GIP_RX_RING 16u
static uint8_t rx_ring[GIP_RX_RING][GIP_TX_MAX];
static volatile uint16_t rx_ring_len[GIP_RX_RING];
static volatile uint8_t rx_head;        /* written by the ISR only */
static volatile uint8_t rx_tail;        /* written by gip_tick() only */
static volatile uint16_t rx_overflow;   /* packets dropped because the ring was full */

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

/* DualSense stick byte (0x80 centred, unsigned) -> GIP signed 16 bit.
 * Y is inverted: the two conventions run opposite ways. */
static uint16_t axis16(uint8_t v, bool invert)
{
    int32_t s = (int32_t)v * 257 - 32768;
    if (invert) s = -s;
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    return (uint16_t)(int16_t)s;
}

/* DualSense 输入状态字节偏移（源工程直接使用 ds5_protocol.h 的枚举，
 * 这里内联同样的数值，扔掉对 ds5_protocol.h 的依赖）：
 *   方向键 nibble: 0=N 1=NE 2=E 3=SE 4=S 5=SW 6=W 7=NW 8=NONE。 */
#define DS5_DPAD_N   0
#define DS5_DPAD_NE  1
#define DS5_DPAD_E   2
#define DS5_DPAD_SE  3
#define DS5_DPAD_S   4
#define DS5_DPAD_SW  5
#define DS5_DPAD_W   6
#define DS5_DPAD_NW  7

/* GIP button word.  Bit order is fixed by the wire format (xpad.c/xone). */
static uint16_t gip_buttons(const uint8_t *p)
{
    uint16_t b = 0;
    const uint8_t face = p[7];      /* dpad nibble + face buttons */
    const uint8_t sh   = p[8];      /* shoulders / create / options / L3 / R3 */
    const uint8_t sys  = p[9];      /* PS / touchpad / mute */

    /* Physical position, not label: Cross->A, Circle->B, Square->X, Triangle->Y. */
    if (face & 0x20) b |= 1u << 4;
    if (face & 0x40) b |= 1u << 5;
    if (face & 0x10) b |= 1u << 6;
    if (face & 0x80) b |= 1u << 7;

    switch (face & 0x0F) {
    case DS5_DPAD_N:  b |= 1u << 8;  break;
    case DS5_DPAD_NE: b |= (1u << 8) | (1u << 11); break;
    case DS5_DPAD_E:  b |= 1u << 11; break;
    case DS5_DPAD_SE: b |= (1u << 9) | (1u << 11); break;
    case DS5_DPAD_S:  b |= 1u << 9;  break;
    case DS5_DPAD_SW: b |= (1u << 9) | (1u << 10); break;
    case DS5_DPAD_W:  b |= 1u << 10; break;
    case DS5_DPAD_NW: b |= (1u << 8) | (1u << 10); break;
    default: break;
    }

    if (sh & 0x01) b |= 1u << 12;   /* L1 -> LB */
    if (sh & 0x02) b |= 1u << 13;   /* R1 -> RB */
    if (sh & 0x10) b |= 1u << 3;    /* Create -> View */
    if (sh & 0x20) b |= 1u << 2;    /* Options -> Menu */
    if (sh & 0x40) b |= 1u << 14;   /* L3 */
    if (sh & 0x80) b |= 1u << 15;   /* R3 */

    /* The Guide bit is informational; the host acts on the 0x07 virtual
     * keycode packet (see gip_tick).  Set it anyway, like joypad-os. */
    if (sys & 0x01) b |= 1u << 1;

    return b;
}

/* ---- header encoding ---------------------------------------------------
 * command | options | sequence | varint(length) [| varint(chunk offset)]
 * The header is padded to an even byte count by setting the continuation bit
 * on the last length byte and appending 0x00 (xone gip_encode_header). */
static uint8_t varint_len(uint32_t v)
{
    uint8_t n = 1;
    while (v > 0x7F) { v >>= 7; n++; }
    return n;
}

static uint8_t put_varint(uint8_t *p, uint32_t v)
{
    uint8_t n = 0;
    do {
        uint8_t b = (uint8_t)(v & 0x7F);
        v >>= 7;
        if (v) b |= 0x80;
        p[n++] = b;
    } while (v);
    return n;
}

static uint8_t build_header(uint8_t *p, uint8_t cmd, uint8_t opts, uint8_t seq,
                            uint32_t len, uint32_t chunk_off)
{
    uint8_t n = 0;
    p[n++] = cmd;
    p[n++] = opts;
    p[n++] = seq;
    n += put_varint(p + n, len);

    if (opts & GIP_OPT_CHUNK) {
        uint8_t actual = (uint8_t)(3 + varint_len(len) + varint_len(chunk_off));
        if (actual & 1) {           /* pad before the chunk-offset varint */
            p[n - 1] |= 0x80;
            p[n++] = 0x00;
        }
        n += put_varint(p + n, chunk_off);
    } else if ((n & 1) == 0) {
        /* header length is already even (3 + 1 = 4 for every length we send) */
    }
    return n;
}

static void start_identify(uint8_t cid)
{
    desc_cid = cid;
    desc_off = 0;
    desc_active = true;
    if (cid == GIP_CID_HEADSET) {
        desc_blob = gip_headset_desc;
        desc_len  = (uint16_t)sizeof(gip_headset_desc);
    } else if (cid == GIP_CID_CFG) {
        desc_blob = gip_cfg_desc;
        desc_len  = (uint16_t)sizeof(gip_cfg_desc);
    } else {
        desc_blob = gip_device_desc;
        desc_len  = (uint16_t)sizeof(gip_device_desc);
    }
    log_info("descriptor requested cid=%u (%u bytes)",
             (unsigned)cid, (unsigned)desc_len);
}

static void queue_identify(uint8_t cid)
{
    uint8_t i;

    if (!desc_active) {
        start_identify(cid);
        return;
    }
    if (cid == desc_cid)
        return;
    for (i = 0; i < desc_qn; i++) {
        if (desc_q[i] == cid)
            return;
    }
    if (desc_qn >= DESC_QMAX)
        return;
    desc_q[desc_qn++] = cid;
    log_info("descriptor cid=%u queued (in flight cid=%u)",
             (unsigned)cid, (unsigned)desc_cid);
}

/* ---- outgoing packets -------------------------------------------------- */
static void send_announce(uint32_t now_ms, uint8_t cid)
{
    uint8_t pkt[4 + sizeof(gip_announce)];
    uint8_t body[sizeof(gip_announce)];
    uint8_t opts;
    uint8_t seq = seq_ctl[(cid < GIP_NCLIENT) ? cid : 0];
    uint8_t h;

    if (cid == GIP_CID_CFG) {
        memcpy(body, gip_cfg_announce, sizeof(body));
        opts = GIP_OPT_INTERNAL | (cid & GIP_CID_MASK);
    } else {
        memcpy(body, gip_announce, sizeof(body));
        if (cid == GIP_CID_HEADSET) {
            body[10] = GIP_HS_PID_LO;
            body[11] = GIP_HS_PID_HI;
            /* Third-party dongle captures put INTERNAL + client id on extra
             * announces, without needs_ack.  Asking for ACK made Windows reply
             * 0x01 and then go silent -- we treated that as "host is talking"
             * and stopped repeating before it ever asked for identify. */
            opts = GIP_OPT_INTERNAL | (cid & GIP_CID_MASK);
        } else {
            opts = GIP_OPT_ACK | GIP_OPT_INTERNAL | (cid & GIP_CID_MASK);
        }
    }
    h = build_header(pkt, GIP_ANNOUNCE, opts, seq, sizeof(body), 0);
    memcpy(pkt + h, body, sizeof(body));
    memcpy(pkt + h + 3, announce_uid, 3);

    if (send_fn && send_fn(pkt, (uint16_t)(h + sizeof(body)))) {
        next_seq(cid);
        if (cid == GIP_CID_HEADSET) {
            hs_announced = true;
            t_last_hs_announce_ms = now_ms;
        } else if (cid == GIP_CID_CFG) {
            cfg_announced = true;
            t_last_cfg_announce_ms = now_ms;
        } else {
            announced = true;
            t_last_announce_ms = now_ms;
        }
        log_info("announce cid=%u pid=%02x%02x (%u bytes)%s",
                 (unsigned)cid, body[11], body[10],
                 (unsigned)(h + sizeof(body)),
                 (cid == GIP_CID_HEADSET
                      ? (hs_host_talked ? "" : " [waiting for headset]")
                      : (cid == GIP_CID_CFG
                             ? (cfg_host_talked ? "" : " [waiting for cfg HID]")
                             : (host_talked ? "" : " [waiting for host]"))));
    }
}

static void send_descriptor_step(void)
{
    const uint16_t total = desc_len;
    uint8_t pkt[GIP_TX_MAX];
    uint8_t opts_cid = GIP_OPT_INTERNAL | (desc_cid & GIP_CID_MASK);
    uint8_t seq = seq_ctl[(desc_cid < GIP_NCLIENT) ? desc_cid : 0];

    if (!desc_blob || total == 0) {
        desc_active = false;
        return;
    }

    if (desc_off < total) {
        uint16_t chunk = (uint16_t)(total - desc_off);
        uint8_t opts = opts_cid | GIP_OPT_CHUNK;
        uint8_t h;

        if (chunk > GIP_CHUNK_DATA) chunk = GIP_CHUNK_DATA;
        if (desc_off == 0) opts |= GIP_OPT_CHUNK_S;

        h = build_header(pkt, GIP_DEV_DESC, opts, seq, chunk,
                         desc_off == 0 ? total : desc_off);
        memcpy(pkt + h, desc_blob + desc_off, chunk);

        if (send_fn && send_fn(pkt, (uint16_t)(h + chunk))) {
            log_info("descriptor cid=%u chunk off=%u len=%u (hdr=%u)",
                     (unsigned)desc_cid, (unsigned)desc_off,
                     (unsigned)chunk, (unsigned)h);
            desc_off = (uint16_t)(desc_off + chunk);
        }
        return;
    }

    {
        uint8_t h = build_header(pkt, GIP_DEV_DESC,
                                 opts_cid | GIP_OPT_CHUNK, seq, 0, total);
        if (send_fn && send_fn(pkt, h)) {
            desc_active = false;
            next_seq(desc_cid);
            log_info("descriptor cid=%u done (%u bytes)",
                     (unsigned)desc_cid, (unsigned)total);
            if (desc_cid == GIP_CID_CFG) {
                cfg_ident_done = true;
                t_last_cfg_hello_ms = 0;
            }
        }
    }
}

/* GIP 0x03 status byte (xone protocol.c field layout, not copied):
 *   bit7     connected -- host drops the client if this is clear
 *   bit4     present in the real-pad capture (0x9b); keep as "has battery"
 *   bits 3:2 type  0 none / 1 AA / 2 rechargeable kit
 *   bits 1:0 level 0 low / 1 normal / 2 high / 3 full
 * We used to send the capture constant 0x9b (kit + full) every time, so
 * Windows always showed a full Xbox One battery. */
#define GIP_STATUS_CONNECTED  0x80
#define GIP_STATUS_BATT_PRES  0x10
#define GIP_BATT_TYPE_KIT     0x08

static uint8_t gip_battery_status_byte(void)
{
    uint8_t pct = batt_pct;
    uint8_t st  = batt_state;
    uint8_t lvl;

    if (pct == GIP_BATT_LEVEL_UNKNOWN)
        return GIP_STATUS_CONNECTED;

    if (st == GIP_BATT_STATE_COMPLETE || pct >= 80)
        lvl = 3;
    else if (pct >= 50)
        lvl = 2;
    else if (pct >= 20)
        lvl = 1;
    else
        lvl = 0;
    return (uint8_t)(GIP_STATUS_CONNECTED | GIP_STATUS_BATT_PRES |
                     GIP_BATT_TYPE_KIT | lvl);
}

static bool send_keepalive(void)
{
    uint8_t status = gip_battery_status_byte();
    uint8_t pkt[8] = { GIP_KEEPALIVE, GIP_OPT_INTERNAL, seq_ctl[0], 0x04,
                       status, 0x01, 0x00, 0x00 };
    if (send_fn && send_fn(pkt, sizeof(pkt))) {
        next_seq(GIP_CID_GAMEPAD);
        last_batt_status = status;
        return true;
    }
    return false;
}

static bool send_headset_status(void)
{
    uint8_t pkt[8] = { GIP_KEEPALIVE,
                       GIP_OPT_INTERNAL | GIP_CID_HEADSET, seq_ctl[1], 0x04,
                       0x9b, 0x01, 0x00, 0x00 };
    if (send_fn && send_fn(pkt, sizeof(pkt))) {
        next_seq(GIP_CID_HEADSET);
        return true;
    }
    return false;
}

static bool enqueue_or_send(const uint8_t *p, uint8_t n)
{
    if (n == 0 || n > sizeof(pend_pkt[0]))
        return false;
    if (pend_n == 0 && send_fn && send_fn(p, n))
        return true;
    if (pend_n >= GIP_PEND_MAX)
        return false;
    memcpy(pend_pkt[pend_n], p, n);
    pend_len[pend_n] = n;
    pend_n++;
    ctl_wanted = true;
    return false;
}

static void drain_pend(void)
{
    if (!pend_n)
        return;
    if (!(send_fn && send_fn(pend_pkt[0], pend_len[0])))
        return;
    if (pend_n == 2) {
        memcpy(pend_pkt[0], pend_pkt[1], pend_len[1]);
        pend_len[0] = pend_len[1];
        pend_n = 1;
    } else {
        pend_n = 0;
    }
}

/* ACK uses the *incoming* sequence (xone gip_acknowledge_pkt). */
static void send_gip_ack(uint8_t cid, uint8_t seq, uint8_t cmd, uint32_t plen)
{
    uint8_t pkt[16];
    uint8_t opts = GIP_OPT_INTERNAL | (cid & GIP_CID_MASK);
    uint8_t h = build_header(pkt, GIP_ACK, opts, seq, 9, 0);

    pkt[h + 0] = 0x00;
    pkt[h + 1] = cmd;
    pkt[h + 2] = opts;
    pkt[h + 3] = (uint8_t)(plen & 0xFF);
    pkt[h + 4] = (uint8_t)((plen >> 8) & 0xFF);
    pkt[h + 5] = 0x00;
    pkt[h + 6] = 0x00;
    pkt[h + 7] = 0x00;
    pkt[h + 8] = 0x00;
    enqueue_or_send(pkt, (uint8_t)(h + 9));
}

static void send_cfg_hid_report(const uint8_t *data, uint8_t n)
{
    uint8_t pkt[48];
    uint8_t seq = seq_ctl[GIP_CID_CFG];
    uint8_t h;

    if (n == 0 || n > 40)
        return;
    h = build_header(pkt, GIP_HID_REPORT,
                     GIP_OPT_INTERNAL | GIP_CID_CFG, seq, n, 0);
    if ((uint16_t)h + n > sizeof(pkt))
        return;
    memcpy(pkt + h, data, n);
    if (send_fn && send_fn(pkt, (uint16_t)(h + n))) {
        next_seq(GIP_CID_CFG);
        hid_pend_n = 0;
        return;
    }
    memcpy(hid_pend, pkt, (size_t)h + n);
    hid_pend_n = (uint8_t)(h + n);
}

static void cfg_slot_send(void)
{
    send_cfg_hid_report(cfg_slot, GIPCFG_SLOT);
    cfg_slot_valid = true;
}

static void send_cfg_hello(void)
{
    uint8_t hello[GIPCFG_SLOT] = { GIP_CFG_HELLO_OP, 0, 0, 0, 0, 0, 0, 0 };

    send_cfg_hid_report(hello, GIPCFG_SLOT);
    log_info("cfg HID hello IN (0x0B once)");
}

static void cfg_fill_get(uint8_t op, uint8_t off)
{
    uint8_t cnt;
    uint8_t avail;

    /* off==0 is a new GET. Rebuilding is required for 0xF9: the app polls
     * status every few seconds with the same op, and a cached window would
     * freeze battery/RSSI at the first read (Xbox One companion display). */
    if (off == 0 || op != cfg_win_op || cfg_win_len == 0) {
        uint32_t n = 0;
        if (cfg_build_fn)
            n = (uint32_t)cfg_build_fn(op, cfg_win, (uint16_t)sizeof(cfg_win));
        if (n > sizeof(cfg_win))
            n = sizeof(cfg_win);
        cfg_win_len = (uint8_t)n;
        cfg_win_op = op;
    }
    memset(cfg_slot, 0, GIPCFG_SLOT);
    cfg_slot[0] = op;
    cfg_slot[1] = off;
    cfg_slot[2] = cfg_win_len;
    avail = (off < cfg_win_len) ? (uint8_t)(cfg_win_len - off) : 0;
    cnt = (avail > 4u) ? 4u : avail;
    cfg_slot[3] = cnt;
    if (cnt)
        memcpy(cfg_slot + 4, cfg_win + off, cnt);
    log_debug("cfg HID GET 0x%02x off=%u tot=%u n=%u",
              op, (unsigned)off, (unsigned)cfg_win_len, (unsigned)cnt);
    cfg_slot_send();
}

static void cfg_try_commit(void)
{
    uint8_t cmd;

    if (cfg_put_len == 0)
        return;
    cmd = cfg_put[0];
    if (!cfg_cmd_fn) {
        /* 没有注入命令钩子：丢弃积累的数据，避免下次写入错位。 */
        cfg_put_len = 0;
        cfg_win_len = 0;
        return;
    }
    if (cfg_put_op == 0xFB) {
        if (cmd == 0x02) {
            cfg_cmd_fn(0xFB, cfg_put, cfg_put_len);
            cfg_put_len = 0;
            cfg_win_len = 0;
            return;
        }
        if (cmd == 0x01 && cfg_put_len >= 41u) {
            /* 1 + 40 字节以上的配置表（表长由应用定义；源工程是 1+24*4）。 */
            cfg_cmd_fn(0xFB, cfg_put, cfg_put_len);
            cfg_put_len = 0;
            cfg_win_len = 0;
        }
        return;
    }
    if (cmd == 0x02 || cmd == 0x03) {
        cfg_cmd_fn(0xF6, cfg_put, cfg_put_len);
        cfg_put_len = 0;
        cfg_win_len = 0;
        return;
    }
    /* Accept the pre-toggle 40-byte body too: an older companion app sends
     * 1 + 40 bytes, and config_set() keeps the new tail byte at its current
     * value on a partial update. */
    if (cmd == 0x01 && cfg_put_len >= 41u) {
        cfg_cmd_fn(0xF6, cfg_put, cfg_put_len);
        cfg_put_len = 0;
        cfg_win_len = 0;
    }
}

static void handle_cfg_hid(const uint8_t *pl, uint16_t n, uint8_t opts,
                           uint8_t host_seq)
{
    uint8_t op, off, cnt;
    uint16_t i;
    bool nonzero = false;

    cfg_hid_seen = true;
    if (!cfg_hid_logged) {
        cfg_hid_logged = true;
        log_info("cfg HID host 0x0B n=%u op=0x%02x",
                 (unsigned)n, n > 0 ? pl[0] : 0);
    }
    log_debug("cfg HID 0x0B opts=0x%02x n=%u %02x %02x %02x",
              opts, (unsigned)n,
              n > 0 ? pl[0] : 0, n > 1 ? pl[1] : 0, n > 2 ? pl[2] : 0);

    if (opts & GIP_OPT_ACK)
        send_gip_ack(GIP_CID_CFG, host_seq, GIP_HID_REPORT, n);

    /* Some stacks prefix report-id 0 on the unnumbered feature. */
    if (n >= 8 && n <= 9 && pl[0] == 0) {
        pl++;
        n--;
    }
    if (n == 0) {
        if (cfg_slot_valid)
            cfg_slot_send();
        return;
    }
    for (i = 0; i < n; i++) {
        if (pl[i]) {
            nonzero = true;
            break;
        }
    }
    if (!nonzero) {
        if (cfg_slot_valid)
            cfg_slot_send();
        return;
    }
    if (n < 3)
        return;

    op  = pl[0];
    off = pl[1];
    cnt = pl[2];

    if ((op == 0xF7 || op == 0xF8 || op == 0xF9 || op == 0xFB) && cnt == 0) {
        cfg_fill_get(op, off);
        return;
    }
    if ((op == 0xF6 || op == 0xFB) && cnt > 0 && cnt <= GIPCFG_DATA) {
        if (n < (uint16_t)(3u + cnt))
            return;
        if ((uint16_t)off + cnt > GIPCFG_PUT_MAX)
            return;
        /* 0xFB is cmd+table (1+24*4=97 B with TP halves) across slots. Fire-and-forget with holes used to
         * commit a scrambled table (dpad lives at the tail). Only append
         * at cfg_put_len; offset 0 starts a new write. */
        if (cfg_put_op != op || off == 0) {
            cfg_put_op = op;
            cfg_put_len = 0;
            memset(cfg_put, 0, sizeof(cfg_put));
        }
        if (off > cfg_put_len) {
            log_error("cfg SET 0x%02x hole: off=%u have=%u, chunk(s) lost -> SET discarded",
                      op, (unsigned)off, (unsigned)cfg_put_len);
            return;
        }
        memcpy(cfg_put + off, pl + 3, cnt);
        if ((uint8_t)(off + cnt) > cfg_put_len)
            cfg_put_len = (uint8_t)(off + cnt);
        log_debug("cfg HID SET 0x%02x off=%u n=%u have=%u",
                  op, (unsigned)off, (unsigned)cnt, (unsigned)cfg_put_len);
        cfg_try_commit();
        return;
    }
}

static void send_audio_ctrl(uint8_t cid, const uint8_t *payload, uint8_t n)
{
    uint8_t pkt[24];
    uint8_t seq = seq_ctl[(cid < GIP_NCLIENT) ? cid : 0];
    uint8_t h;

    if (n == 0 || n > 12)
        return;
    h = build_header(pkt, GIP_AUDIO_CTRL,
                     GIP_OPT_INTERNAL | (cid & GIP_CID_MASK), seq, n, 0);
    memcpy(pkt + h, payload, n);
    enqueue_or_send(pkt, (uint8_t)(h + n));
    next_seq(cid); /* sequence is baked in even if the packet is queued */
    /* 3.22.71：FORMAT 只在枚举时出现，保留；VOLUME 等每次调音量都有，降为 DBG。
     * 注意：杰理 log_xxx 在 LOG_BY_CONST 模式下展开为复合语句，作为
     * if/else 的分支时必须带花括号。 */
    if (n >= 1 && payload[0] == GIP_AUD_FORMAT) {
        log_info("audio ctrl TX cid=%u FORMAT %u bytes", (unsigned)cid, (unsigned)n);
    } else if (n >= 1) {
        log_debug("audio ctrl TX cid=%u %s %u bytes",
                  (unsigned)cid, payload[0] == GIP_AUD_VOLUME ? "VOLUME" : "sub",
                  (unsigned)n);
    }
}

/* Wired headset jack reports an initial volume so the host will create the
 * usbaudio child (xone gip_headset_op_audio_volume).  Mute=UNMUTED, out/chat/in
 * 100/50/100 -- same numbers xone later writes from the host side. */
static void send_headset_volume(void)
{
    static const uint8_t vol[8] = {
        GIP_AUD_VOLUME, GIP_AUD_UNMUTED, 100, 50, 100, 0x00, 0x00, 0x00
    };
    send_audio_ctrl(GIP_CID_HEADSET, vol, (uint8_t)sizeof(vol));
}

/* xone registers PCM only after the headset is powered *and* has reported
 * an initial volume.  Windows 3.21.112 sent SLEEP (mode=1) then FORMAT then
 * ON (mode=0); a VOLUME while still asleep is dropped. */
static void try_headset_volume(void)
{
    if (!hs_fmt_ok || !hs_on || hs_vol_sent)
        return;
    hs_vol_sent = true;
    send_headset_volume();
}

static void send_guide(bool pressed)
{
    uint8_t pkt[6];
    uint8_t h = build_header(pkt, GIP_VIRTUAL_KEY, GIP_OPT_ACK | GIP_OPT_INTERNAL,
                             seq_in, 2, 0);
    pkt[h + 0] = pressed ? 0x01 : 0x00;
    pkt[h + 1] = 0x5B;                  /* virtual keycode: Guide */
    if (send_fn && send_fn(pkt, (uint16_t)(h + 2))) {
        seq_in++;
        if (!seq_in) seq_in = 1;
        guide_edge_valid = false;
        log_info("guide virtual key %s", pressed ? "down" : "up");
    }
    /* on failure the flag stays set: retry on the next tick */
}

/* ---- incoming packets -------------------------------------------------- */

/* ---- H42 / default-profile rumble scheduler (duration/delay/repeat) ------
 *
 * GIP 0x09 payload after the 1-byte reserved: mask, LT, RT, L, R, on, off,
 * repeat (docs/gip-xbox-one-design.md; H42 FUN_ram parse @ cmd==9).  Units are
 * 10 ms.  Semantics aligned with Xbox PulseOn/PulseOff/Repeat + H42 gates:
 *   - duration (on) == 0 -> do not enqueue (leave in-flight schedule alone)
 *   - delay (off) waits before the first ON and between repeats
 *   - repeat = additional plays after the first ON
 *   - duration == 0xFF -> hold until the next packet (games refresh / stop)
 * Custom / Off profiles still forward immediately and cancel any schedule.
 */
#define GIP_RUMBLE_UNIT_MS  10u
enum {
    GIP_RUMBLE_IDLE = 0,
    GIP_RUMBLE_DELAY,
    GIP_RUMBLE_ON,
    GIP_RUMBLE_GAP
};

/* 当前时间（ms），由 gip_tick()/gip_set_time() 更新，模块内部不读硬件。 */
static uint32_t gip_now_ms;

static struct {
    uint8_t phase;
    uint8_t duration;     /* 10 ms units; 0xFF = hold */
    uint8_t delay;        /* 10 ms units */
    uint8_t repeats_left;
    uint32_t deadline_ms;
    uint8_t pending[10];  /* xin-shaped magnitudes for the next ON */
} rumble_sched;

static void rumble_emit(const uint8_t *xin)
{
    if (out_cb)
        out_cb(xin, 10);
}

static void rumble_emit_stop(void)
{
    static const uint8_t silent[10] = {
        0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    rumble_emit(silent);
}

static void rumble_sched_cancel(void)
{
    if (rumble_sched.phase != GIP_RUMBLE_IDLE) {
        rumble_sched.phase = GIP_RUMBLE_IDLE;
        rumble_emit_stop();
    } else {
        rumble_sched.phase = GIP_RUMBLE_IDLE;
    }
}

static void rumble_sched_tick(uint32_t now_ms)
{
    uint8_t phase = rumble_sched.phase;

    if (phase == GIP_RUMBLE_IDLE)
        return;
    /* duration 0xFF = hold until a newer packet replaces the schedule. */
    if (phase == GIP_RUMBLE_ON && rumble_sched.duration == 0xFF)
        return;
    if ((int32_t)(now_ms - rumble_sched.deadline_ms) < 0)
        return;

    if (phase == GIP_RUMBLE_DELAY || phase == GIP_RUMBLE_GAP) {
        rumble_emit(rumble_sched.pending);
        rumble_sched.phase = GIP_RUMBLE_ON;
        if (rumble_sched.duration == 0xFF)
            return;
        rumble_sched.deadline_ms =
            now_ms + (uint32_t)rumble_sched.duration * GIP_RUMBLE_UNIT_MS;
        return;
    }

    /* GIP_RUMBLE_ON expired -> stop, then maybe repeat after delay. */
    rumble_emit_stop();
    if (rumble_sched.repeats_left > 0) {
        rumble_sched.repeats_left--;
        if (rumble_sched.delay > 0) {
            rumble_sched.phase = GIP_RUMBLE_GAP;
            rumble_sched.deadline_ms =
                now_ms + (uint32_t)rumble_sched.delay * GIP_RUMBLE_UNIT_MS;
        } else {
            rumble_emit(rumble_sched.pending);
            rumble_sched.phase = GIP_RUMBLE_ON;
            if (rumble_sched.duration != 0xFF) {
                rumble_sched.deadline_ms =
                    now_ms + (uint32_t)rumble_sched.duration * GIP_RUMBLE_UNIT_MS;
            }
        }
        return;
    }
    rumble_sched.phase = GIP_RUMBLE_IDLE;
}

static void rumble_sched_start(const uint8_t *xin, uint8_t duration,
                               uint8_t delay, uint8_t repeat, uint32_t now_ms)
{
    memcpy(rumble_sched.pending, xin, 10);
    rumble_sched.duration = duration;
    rumble_sched.delay = delay;
    rumble_sched.repeats_left = repeat;

    if (delay > 0) {
        /* New packet replaces any in-flight pulse; silence during startDelay. */
        rumble_emit_stop();
        rumble_sched.phase = GIP_RUMBLE_DELAY;
        rumble_sched.deadline_ms =
            now_ms + (uint32_t)delay * GIP_RUMBLE_UNIT_MS;
        return;
    }

    rumble_emit(xin);
    rumble_sched.phase = GIP_RUMBLE_ON;
    if (duration == 0xFF)
        return;
    rumble_sched.deadline_ms =
        now_ms + (uint32_t)duration * GIP_RUMBLE_UNIT_MS;
}

static void rumble_report(const uint8_t *d, uint32_t len)
{
    uint8_t motors, lt, rt, left, right;
    /* 10 bytes: the 8 the XUSB persona uses, plus the two TRIGGER magnitudes at
     * [8]/[9].  XInput has no trigger channel, so they would otherwise be lost;
     * the caller maps them onto the DualSense adaptive-trigger actuators. */
    uint8_t xin[10] = { 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                        0x00, 0x00 };
    bool h42_gates;
    uint8_t duration, delay, repeat;

    if (len < 6) return;
    motors = d[1];
    lt     = d[2];
    rt     = d[3];
    left   = d[4];
    right  = d[5];
    duration = (len >= 7) ? d[6] : 1;
    delay    = (len >= 8) ? d[7] : 0;
    repeat   = (len >= 9) ? d[8] : 0;

    /* H42 / default profile (源工程 xbox_gip_ffb_mode == 2): duration==0 does
     * not enqueue, and all four mask bits gate their channel.  Custom profile
     * (1) keeps the pre-3.22.98 path. 这里由 gip_set_ffb_h42() 选择。 */
    h42_gates = ffb_h42;
    if (h42_gates && duration == 0)
        return;

    /* Host GIP rumble keeps mask=0x0f even when motors are 0, so a "silence
     * edge" almost never fires.  LOG_INF here used to be compiled in and a
     * 50-char line is ~4 ms of blocking UART; that delay itself made the
     * 100 ms limiter fire on every packet (3.21.97 field log).  Debug only --
     * the payload still goes to out_cb every time. */
    if (0)
        log_debug("rumble mask=0x%02x LT=%u RT=%u L=%u R=%u d=%u off=%u rep=%u",
              motors, lt, rt, left, right, duration, delay, repeat);

    /* Hand the BT side the same 8-byte shape the XUSB persona produces, so the
     * caller's existing translation (and the DS "stop rumble" transition)
     * is reused unchanged.  Bit0 = right/weak, bit1 = left/strong. */
    if (motors & 0x02) xin[3] = left;
    if (motors & 0x01) xin[4] = right;

    /* Trigger motors: bit3=LT, bit2=RT.  Custom profile always forwards the
     * host magnitudes (pre-3.22.98); default/H42 honour the mask bits. */
    if (h42_gates) {
        if (motors & 0x08) xin[8] = lt;
        if (motors & 0x04) xin[9] = rt;
        rumble_sched_start(xin, duration, delay, repeat,
                           gip_now_ms ? gip_now_ms : 1);
    } else {
        rumble_sched_cancel();
        xin[8] = lt;
        xin[9] = rt;
        rumble_emit(xin);
    }
}

static void parse_rx(void)
{
    uint8_t pkt[GIP_TX_MAX];
    uint16_t len;
    uint8_t cmd, opts, hdr = 3;
    uint32_t plen = 0;
    uint32_t chunk_off = 0;
    uint8_t shift = 0;
    int irq_flags;

    /* Snapshot the ISR mailbox with IRQs masked.  Without this, a second OUT
     * during the copy tears the packet or drops POWER/DESC under rumble load.
     * 杰理平台上用 local_irq_save/restore 代替 taskENTER_CRITICAL。 */
    local_irq_save(irq_flags);
    if (rx_tail == rx_head) {
        local_irq_restore(irq_flags);
        return;
    }
    {
        uint8_t t = rx_tail;
        len = rx_ring_len[t];
        if (len > sizeof(pkt)) len = sizeof(pkt);
        memcpy(pkt, rx_ring[t], len);
        rx_tail = (uint8_t)((t + 1u) % GIP_RX_RING);
    }
    local_irq_restore(irq_flags);

    if (len < 4) {
        log_error("RX short packet (%u bytes) dropped", (unsigned)len);
        return;
    }
    cmd  = pkt[0];
    opts = pkt[1];

    while (hdr < len) {
        uint8_t b = pkt[hdr++];
        plen |= (uint32_t)(b & 0x7F) << shift;
        shift += 7;
        if (!(b & 0x80)) break;
    }
    if (opts & GIP_OPT_CHUNK) {
        shift = 0;
        while (hdr < len) {
            uint8_t b = pkt[hdr++];
            chunk_off |= (uint32_t)(b & 0x7F) << shift;
            shift += 7;
            if (!(b & 0x80)) break;
        }
    }

    {
        uint8_t cid = opts & GIP_CID_MASK;

    if (0)
        log_debug("RX cmd=0x%02x opts=0x%02x cid=%u len=%u off=%u",
              cmd, opts, (unsigned)cid, (unsigned)plen, (unsigned)chunk_off);

    if (!host_talked) {
        host_talked = true;
        log_info("host talks (first cmd=0x%02x cid=%u) -- pad announce repeats stop",
                 cmd, (unsigned)cid);
    }
    if (cid == GIP_CID_HEADSET && !hs_host_talked &&
        cmd != GIP_ACK) {
        /* ACK of the announce is not "the host accepted this client".
         * Stop repeating only when it asks for identify / power / audio. */
        hs_host_talked = true;
        log_info("headset host talks (cmd=0x%02x)", cmd);
    } else if (cid == GIP_CID_HEADSET && cmd == GIP_ACK && !hs_host_talked) {
        log_info("headset ACK (announce still repeating until 0x04)");
    }
    if (cid == GIP_CID_CFG && !cfg_host_talked && cmd != GIP_ACK) {
        cfg_host_talked = true;
        log_info("cfg host talks (cmd=0x%02x)", cmd);
    } else if (cid == GIP_CID_CFG && cmd == GIP_ACK && !cfg_host_talked) {
        log_info("cfg ACK (announce still repeating until 0x04)");
    }

    switch (cmd) {
    case GIP_DEV_DESC:
#if GIP_TX_LEVEL >= 1
        log_debug("descriptor requested -> reply MUTED (TX_LEVEL=%d)", GIP_TX_LEVEL);
        break;
#else
        queue_identify(cid);
        break;
#endif

    case GIP_POWER_MODE:
    case GIP_WAKEUP:
        if (cid == GIP_CID_HEADSET) {
            uint8_t mode = (hdr < len) ? pkt[hdr] : 0xFF;
            log_info("headset power/wake cmd=0x%02x mode=0x%02x",
                     cmd, mode);
            if (!hs_status_sent &&
                (cmd == GIP_WAKEUP || mode == GIP_PWR_ON || hdr >= len)) {
                hs_on = true;
                if (send_headset_status()) {
                    hs_status_sent = true;
                    log_info("headset status 0x03 sent");
                }
                try_headset_volume();
            }
            break;
        }
        if (cid == GIP_CID_CFG) {
            uint8_t mode = (hdr < len) ? pkt[hdr] : 0xFF;
            log_info("cfg power/wake cmd=0x%02x mode=0x%02x",
                     cmd, mode);
            break;
        }
        if (!powered) {
            powered = true;
            log_info("powered on (cmd=0x%02x)", cmd);
            if (send_keepalive()) {
                log_info("status 0x03 sent (right after power-on)");
            }
        }
        break;

    case GIP_RUMBLE:
        if (cid != GIP_CID_GAMEPAD)
            break;
        if (!powered) {
            powered = true;
            log_info("powered on (cmd=0x09)");
        }
        if (hdr <= len) rumble_report(pkt + hdr, len - hdr);
        break;

    case GIP_AUDIO_CTRL: {
        const uint8_t *pl = pkt + hdr;
        uint16_t n = (len > hdr) ? (uint16_t)(len - hdr) : 0;
        uint8_t host_seq = pkt[2];

        /* 3.22.71：只有 FORMAT 留在 INF，音量等其它子命令降为 DBG。 */
        if (n >= 3 && pl[0] == GIP_AUD_FORMAT) {
            log_info("audio ctrl cid=%u opts=0x%02x FORMAT %02x %02x %02x",
                     (unsigned)cid, opts, pl[0], pl[1], pl[2]);
        } else if (n >= 3) {
            log_debug("audio ctrl cid=%u opts=0x%02x sub %02x %02x %02x",
                      (unsigned)cid, opts, pl[0], pl[1], pl[2]);
        } else {
            log_debug("audio ctrl cid=%u payload=%u",
                      (unsigned)cid, (unsigned)n);
        }
        /* Host FORMAT (0x02, in, out) must be echoed; xboxgip retries
         * until the device accepts.  Same for a later VOLUME (0x03). */
        if (opts & GIP_OPT_ACK)
            send_gip_ack(cid, host_seq, GIP_AUDIO_CTRL, n);
        if (n >= 3 && pl[0] == GIP_AUD_FORMAT) {
            send_audio_ctrl(cid, pl, 3);
            if (cid == GIP_CID_HEADSET) {
                /* pl[2] = downstream / render (MS-GIPUSB table 67). */
                if (pl[2] == 0x05)
                    hs_render_pcm = 32;
                else if (pl[2] == 0x06)
                    hs_render_pcm = 64;
                else if (pl[2] == 0x0F)
                    hs_render_pcm = 96;
                else
                    hs_render_pcm = 192;
                hs_fmt_ok = true;
                try_headset_volume();
            }
        } else if (n >= 1 && pl[0] == GIP_AUD_VOLUME) {
            log_debug("host volume cid=%u mute=%u out=%u chat=%u in=%u",
                      (unsigned)cid,
                      n > 1 ? pl[1] : 0, n > 2 ? pl[2] : 0,
                      n > 3 ? pl[3] : 0, n > 4 ? pl[4] : 0);
            if (cid == GIP_CID_HEADSET && n > 2) {
                /* Host sends linear 0-100. DualSense speaker DSP mainly
                 * uses 0x3d-0x64 (61-100); 1:1 HID left the first ~60% of
                 * the mixer dead. UAC gets a dB curve from Windows; GIP
                 * does not, so stretch the percent onto that window. 0
                 * stays 0 so mixer-zero / mute still silences.
                 * 移植后不再直接调用 state_mgr，而是保存在模块内，
                 * 由 gip_get_headset_volume() 交给调用方应用。 */
                int p = pl[2];
                int vol;
                if (p <= 0)
                    vol = 0;
                else if (p >= 100)
                    vol = 0x64;
                else
                    vol = 0x3d + (p * (0x64 - 0x3d) + 50) / 100;
                hs_volume = (uint8_t)vol;
                if (n > 1)
                    hs_muted = (pl[1] != GIP_AUD_UNMUTED) ? 1 : 0;
            }
        }
        break;
    }

    case GIP_HID_REPORT:
        if (cid == GIP_CID_CFG && hid_tunnel_enabled) {
            const uint8_t *pl = pkt + hdr;
            uint16_t n = (len > hdr) ? (uint16_t)(len - hdr) : 0;
            handle_cfg_hid(pl, n, opts, pkt[2]);
        }
        break;

    case GIP_ACK:
        break;

    case GIP_AUTH:
    case GIP_FINAL_AUTH:
        break;

    default:
        if (cid == GIP_CID_CFG) {
            log_info("cfg RX cmd=0x%02x opts=0x%02x n=%u",
                     cmd, opts, (unsigned)plen);
        }
        break;
    }
    }
}

/* ---- public API -------------------------------------------------------- */
static void gip_state_reset(void)
{
    configured = false;
    announced  = false;
    powered    = false;
    last_batt_status = 0xFF;
    hs_announced = false;
    hs_host_talked = false;
    hs_status_sent = false;
    hs_vol_sent = false;
    hs_fmt_ok = false;
    hs_on = false;
    hs_render_pcm = 192;
    hs_volume = 100;
    hs_muted = 0;
    cfg_announced = false;
    cfg_host_talked = false;
    cfg_ident_done = false;
    cfg_hid_seen = false;
    cfg_hello_sent = false;
    cfg_hid_logged = false;
    t_last_cfg_hello_ms = 0;
    guide_down = false;
    guide_edge = false;
    guide_edge_valid = false;

    host_talked = false;
    t_configured_ms = 0;
    t_last_announce_ms = 0;
    t_last_hs_announce_ms = 0;
    t_last_cfg_announce_ms = 0;
    t_last_keepalive_ms = 0;
    ctl_wanted = false;

    seq_in  = 1;
    seq_ctl[0] = 1;
    seq_ctl[1] = 1;
    seq_ctl[2] = 1;

    desc_active = false;
    desc_off    = 0;
    desc_cid    = 0;
    desc_blob   = NULL;
    desc_len    = 0;
    desc_qn     = 0;
    hid_pend_n  = 0;
    pend_n      = 0;
    cfg_win_len = 0;
    cfg_win_op  = 0;
    cfg_put_len = 0;
    cfg_slot_valid = false;

    input_state_len = 0;
    input_state_valid = false;

    rumble_sched.phase = GIP_RUMBLE_IDLE;

    rx_head = 0;
    rx_tail = 0;
    rx_overflow = 0;
}

void gip_init(gip_send_fn_t send, gip_output_cb_t out)
{
    send_fn = send;
    out_cb  = out;

    /* 钩子 / UID / 电量 / 隧道开关属于平台侧配置，不随 USB 复位丢失；
     * 协议状态由 gip_state_reset() 清空。 */
    gip_state_reset();
}

void gip_on_usb_reset(void)
{
    /* 源工程是 gip_init(send_fn, out_cb)：这里只清协议状态，保留注入的回调。 */
    gip_state_reset();
}

void gip_on_usb_configured(void)
{
    configured = true;
    announced  = false;
    hs_announced = false;
    hs_host_talked = false;
    cfg_announced = false;
    cfg_host_talked = false;
    cfg_ident_done = false;
    cfg_hid_seen = false;
    cfg_hello_sent = false;
    cfg_hid_logged = false;
    t_configured_ms = 0;        /* first tick stamps it */
    t_last_hs_announce_ms = 0;
    t_last_cfg_announce_ms = 0;
    t_last_cfg_hello_ms = 0;
    log_info("configured -- announce in %d ms", GIP_ANNOUNCE_DELAY);
}

void gip_on_out(const uint8_t *data, uint16_t len)
{
    uint8_t h, next;

    if (!data || len == 0 || len > GIP_TX_MAX) return;
    h = rx_head;
    next = (uint8_t)((h + 1u) % GIP_RX_RING);
    if (next == rx_tail) {      /* full: drop the newest, keep the order */
        rx_overflow++;
        return;
    }
    memcpy(rx_ring[h], data, len);
    rx_ring_len[h] = len;
    rx_head = next;             /* publish last */
}

/* Resting payload a real controller reports before the host powers it on
 * (GP2040-CE `xboneIdle` / joypad-os `xbone_idle_payload`). */
static const uint8_t gip_idle_payload[32] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff,
    0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* 没有输入数据时使用的中性状态：摇杆居中、方向键 NONE。 */
static const uint8_t gip_neutral_state[GIP_INPUT_STATE_MIN] = {
    0x80, 0x80, 0x80, 0x80, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00,
};

static uint16_t gip_encode_input_inner(const uint8_t *state, uint8_t len,
                                       uint8_t *dst)
{
    if (!dst)
        return 0;
    if (!state || len < GIP_INPUT_STATE_MIN) {
        /* 未给出有效状态：优先使用 gip_set_input() 最近一帧，否则用中性值。 */
        if (input_state_valid)
            state = input_state;
        else
            state = gip_neutral_state;
    }

    dst[0] = GIP_INPUT;
    dst[1] = 0x00;
    dst[2] = seq_in;
    dst[3] = 44;                /* payload length 0x2C: the real controller's */

    /* Until the host powers us on (GIP 0x05 POWER_MODE / 0x0A WAKEUP /
     * 0x09 RUMBLE) a real controller keeps reporting the "at rest" copy, and
     * both reference implementations stream idle reports while they wait
     * (GP2040 uses them to keep the host alive).  Windows' dc1-controller +
     * xboxgip waits for that stream: with the 3.21.51 "send nothing" gate in
     * place it bound our device but never sent IDENTIFY (observed on 3.21.53
     * FS) -- i.e. both sides were waiting for each other. */
    if (!powered) {
        static bool idle_logged;
        if (!idle_logged) {
            idle_logged = true;
            log_info("idle input until the host powers us on");
        }
        memcpy(dst + 4, gip_idle_payload, sizeof(gip_idle_payload));
        memset(dst + 4 + sizeof(gip_idle_payload), 0,
               44 - (uint16_t)sizeof(gip_idle_payload));
        seq_in++;
        if (!seq_in) seq_in = 1;
        return GIP_INPUT_PKT_LEN;
    }

    {
        uint16_t b = gip_buttons(state);
        dst[4] = (uint8_t)(b & 0xFF);
        dst[5] = (uint8_t)(b >> 8);
    }

    {
        uint16_t lt = (uint16_t)state[4] * 4;
        uint16_t rt = (uint16_t)state[5] * 4;
        if (lt > 1023) lt = 1023;
        if (rt > 1023) rt = 1023;
        put16(dst + 6, lt);
        put16(dst + 8, rt);
    }

    put16(dst + 10, axis16(state[0], false));   /* LX */
    put16(dst + 12, axis16(state[1], true));    /* LY */
    put16(dst + 14, axis16(state[2], false));   /* RX */
    put16(dst + 16, axis16(state[3], true));    /* RY */
    memset(dst + 18, 0, 30);                    /* reserved, 44-byte payload */

    seq_in++;
    if (!seq_in) seq_in = 1;

    /* Guide is reported out of band, on the button's edges. */
    {
        bool now = (state[9] & 0x01) != 0;
        if (now != guide_down) {
            guide_down = now;
            guide_edge = now;
            guide_edge_valid = true;
        }
    }

    return GIP_INPUT_PKT_LEN;
}

void gip_set_input(const uint8_t *state, uint8_t len)
{
    if (!state || len < GIP_INPUT_STATE_MIN)
        return;
    if (len > GIP_INPUT_STATE_MAX)
        len = GIP_INPUT_STATE_MAX;
    memcpy(input_state, state, len);
    input_state_len = len;
    input_state_valid = true;
}

uint16_t gip_encode_input(const uint8_t *state, uint8_t len, uint8_t *dst)
{
    return gip_encode_input_inner(state, len, dst);
}

uint16_t gip_get_input_packet(uint8_t *dst)
{
    if (input_state_valid)
        return gip_encode_input_inner(input_state, input_state_len, dst);
    return gip_encode_input_inner(NULL, 0, dst);
}

uint8_t gip_is_ready(void)
{
    return powered ? 1 : 0;
}

bool gip_powered_on(void)
{
    return powered;
}

uint16_t gip_headset_render_pcm_bytes(void)
{
    return hs_render_pcm;
}

void gip_get_headset_volume(uint8_t *vol, uint8_t *muted)
{
    if (vol)
        *vol = hs_volume;
    if (muted)
        *muted = hs_muted;
}

void gip_set_battery(uint8_t pct, uint8_t state)
{
    batt_pct = pct;
    batt_state = state;
}

void gip_set_uid(const uint8_t uid[3])
{
    if (!uid)
        return;
    memcpy(announce_uid, uid, 3);
}

void gip_set_hid_tunnel(uint8_t enable)
{
    hid_tunnel_enabled = (enable != 0);
}

void gip_set_cfg_hooks(gip_cfg_build_fn_t build, gip_cfg_cmd_fn_t cmd)
{
    cfg_build_fn = build;
    cfg_cmd_fn = cmd;
}

void gip_set_ffb_h42(uint8_t enable)
{
    ffb_h42 = (enable != 0);
}

void gip_set_time(uint32_t ms)
{
    gip_now_ms = ms ? ms : 1;
}

void gip_tick(uint32_t now_ms)
{
    if (!configured) return;

    if (!t_configured_ms) t_configured_ms = now_ms ? now_ms : 1;
    if (powered && t_last_keepalive_ms == 0) t_last_keepalive_ms = now_ms;

    gip_now_ms = now_ms ? now_ms : 1;

    while (rx_head != rx_tail)
        parse_rx();
    if (rx_overflow) {
        uint16_t o = rx_overflow;
        rx_overflow = 0;
        log_error("OUT ring overflow: %u packet(s) dropped", (unsigned)o);
    }

    /* Duration/delay/repeat scheduler must run even when no control TX is
     * pending (gip_tick otherwise returns early on !ctl_wanted). */
    rumble_sched_tick(gip_now_ms);

    if (!desc_active && desc_qn) {
        uint8_t c = desc_q[0];
        if (desc_qn == 2)
            desc_q[0] = desc_q[1];
        desc_qn--;
        start_identify(c);
    }

    /* Work out what the endpoint is needed for this tick.  While any control
     * packet is pending the input path yields (gip_control_pending()), so the
     * announce / descriptor chunks / keepalive always get a slot. */
    bool want_desc      = desc_active;
    bool want_guide     = guide_edge_valid;
    bool want_announce  = !host_talked &&
                          (announced
                             ? (t_last_announce_ms != 0 &&
                                (now_ms - t_last_announce_ms) >= GIP_ANNOUNCE_REPEAT)
                             : ((now_ms - t_configured_ms) >= GIP_ANNOUNCE_DELAY));
    /* Headset announce: never pin ctl_wanted every tick.  3.21.114/115 used
     * `!hs_announced -> true`, so once the pad was powered the input path
     * yielded forever until the first cid=1 announce landed.  If that send
     * kept failing (endpoint busy), XInput saw a dead pad while Windows
     * Settings still ate the rare report as UI navigation (left stick = down).
     * 目标工程没有 ISO 音频通道，这里去掉 XBOX_GIP_ISO_AUDIO 条件，
     * 由调用方用 gip_set_hid_tunnel / 不适用时忽略。 */
    bool want_hs_announce = powered && !hs_host_talked &&
                            (t_last_hs_announce_ms == 0 ||
                             (now_ms - t_last_hs_announce_ms) >=
                             (hs_announced ? (uint32_t)GIP_ANNOUNCE_REPEAT
                                           : (uint32_t)GIP_HS_ANNOUNCE_RETRY_MS));
    /* Config HID client: same cadence as the headset, independent of ISO.
     * Wait until the pad is powered so xboxgip has already bound Gamepad. */
    bool want_cfg_announce = hid_tunnel_enabled && powered && !cfg_host_talked &&
                             (t_last_cfg_announce_ms == 0 ||
                              (now_ms - t_last_cfg_announce_ms) >=
                              (cfg_announced ? (uint32_t)GIP_ANNOUNCE_REPEAT
                                             : (uint32_t)GIP_HS_ANNOUNCE_RETRY_MS));
    bool want_cfg_hello = hid_tunnel_enabled && cfg_ident_done && !cfg_hid_seen &&
                          !cfg_hello_sent;
    bool want_keepalive = host_talked && powered && t_last_keepalive_ms != 0 &&
                          ((now_ms - t_last_keepalive_ms) >= GIP_KEEPALIVE_MS ||
                           gip_battery_status_byte() != last_batt_status);
    bool want_pend = pend_n != 0;
    bool want_hid  = hid_pend_n != 0;

    ctl_wanted = want_desc || want_pend || want_hid || want_guide ||
                 want_announce || want_hs_announce || want_cfg_announce ||
                 want_cfg_hello || want_keepalive;
    if (!ctl_wanted) return;

    /* The descriptor transfer outranks everything else. */
    if (want_desc) {
        send_descriptor_step();
        return;
    }
    if (want_pend) {
        drain_pend();
        return;
    }
    if (want_hid) {
        if (send_fn && send_fn(hid_pend, hid_pend_n)) {
            next_seq(GIP_CID_CFG);
            hid_pend_n = 0;
        }
        return;
    }
    if (want_guide) {
        send_guide(guide_edge);
        return;
    }
    if (want_announce) {
        send_announce(now_ms, GIP_CID_GAMEPAD);
        return;
    }
    if (want_hs_announce) {
        send_announce(now_ms, GIP_CID_HEADSET);
        if (!hs_announced)
            t_last_hs_announce_ms = now_ms ? now_ms : 1;
        return;
    }
    if (want_cfg_announce) {
        send_announce(now_ms, GIP_CID_CFG);
        if (!cfg_announced)
            t_last_cfg_announce_ms = now_ms ? now_ms : 1;
        return;
    }
    if (want_cfg_hello) {
        send_cfg_hello();
        cfg_hello_sent = true;
        t_last_cfg_hello_ms = now_ms ? now_ms : 1;
        return;
    }
    if (send_keepalive())
        t_last_keepalive_ms = now_ms;
}
