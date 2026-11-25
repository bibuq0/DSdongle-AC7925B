#ifndef GIP_H
#define GIP_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Xbox One / Series "Game Input Protocol" (GIP) device engine.
 *
 * 移植自 ds5dongle-bl616-master/src/gip.c（BL616 + FreeRTOS 版本），
 * 适配杰理 AC7925B SDK（uCOS + 裸机回调）：
 *   - 不引用任何 RTOS / 任务 / 队列 / 定时器 API；
 *   - 时间由调用方传入（gip_tick(now_ms) / gip_set_time(ms)），模块内不读硬件；
 *   - 发送由调用方注入 gip_send_fn_t，输出（震动）由 gip_output_cb_t 回传；
 *   - 日志使用杰理 log_info / log_error（LOG_TAG = "[GIP]"）；
 *   - 不使用 malloc/free，全部为静态数组；单次调用栈 < 1KB。
 *
 * 上下文约定（与源工程一致，不要改）：
 *   - gip_on_out()     在 USB OUT 中断里调用：只做 memcpy + 环形缓冲 head 推进；
 *   - gip_tick()       在主循环 / 任务上下文调用（建议 1~10ms 一次）：解析 OUT、
 *                      构造并发送 announce / descriptor / keepalive / guide 等；
 *   - gip_encode_input / gip_get_input_packet 在任务上下文调用。
 *
 * 依赖（调用方必须提供 / 保证）：
 *   1. gip_send_fn_t  send：把 pkt 原样写到 GIP IN 端点（不添加/删除字节），
 *      端点忙或未配置时返回 false。返回 true 表示已排队/已发送。
 *   2. 主循环周期调用 gip_tick(now_ms)，now_ms 为单调递增毫秒（可回绕）。
 *   3. USB 事件：SET_CONFIGURATION -> gip_on_usb_configured()；
 *      BUS RESET / 重新枚举 -> gip_on_usb_reset()。
 *   4. USB OUT 端点收到数据 -> gip_on_out(data, len)（中断上下文）。
 *   5. 若需要输入报文，周期调用 gip_set_input() + gip_get_input_packet()，
 *      再自行通过输入端点发出（或直接 gip_encode_input()）。
 */

/*
 * 发送单个 GIP 包的最大长度（6B 头 + 58B 数据 = 一个满 64B 端点）。
 * 同时是 OUT 环单包最大长度。
 */
#define GIP_TX_MAX        64

/*
 * 输入报文总长度：4B 头 + 44B 负载 = 真实手柄 report 大小
 * （头里的长度字节为 0x2C）。源工程曾用 36B（负载 0x20），
 * Windows 驱动按手柄的固定布局解析，短报文是已知偏差。
 */
#define GIP_INPUT_PKT_LEN 48

/*
 * 输入状态（DualSense 输入报文负载，从 LX 开始）的长度约定：
 *   state[0] = LX   state[1] = LY   state[2] = RX   state[3] = RY  (0x80 居中)
 *   state[4] = L2   state[5] = R2   state[6] = seq
 *   state[7] = 方向键 + 面键   state[8] = 肩键 / create / options / L3 / R3
 *   state[9] = PS / 触摸板 / mute
 * 只读取前 10 字节；常见长度 63（USB 输入报文负载）或 43。
 */
#define GIP_INPUT_STATE_MIN 10
#define GIP_INPUT_STATE_MAX 63

/*
 * P0 崩溃定位开关（源工程 3.21.50 保留）。
 *
 * Windows 自带 xboxgip.sys 会为这个设备加载（XGIP10 兼容 ID 生效），
 * 然后在 WDF 框架里以 BugCheck 0x7E / 0xC0000005（访问违例）崩溃。
 * 这个开关把发往主机的流量分级，便于用尽量少的蓝屏定位触发点：
 *
 *   0 = 全部发送（3.21.49 行为）
 *   1 = 对 0x04 描述符请求不做应答（首要嫌疑：驱动从这 202 字节里解析
 *       偏移，分片传输拼错会把它带到野指针）
 *   2 = 完全不发包（announce / keepalive / input 全部静音）
 *
 * 每一级都会打印日志，所以即使会话以蓝屏结束，也能看出握手走到哪一步。
 */
#ifndef GIP_TX_LEVEL
#define GIP_TX_LEVEL 0
#endif

/* 发送一个包到 Xbox IN 端点。端点忙或设备尚未配置时返回 false。 */
typedef bool (*gip_send_fn_t)(const uint8_t *pkt, uint16_t len);

/*
 * 把 GIP 0x09 震动报文翻译成 10 字节 XInput 形状（与源工程一致）：
 *   [0]=0x00 [1]=0x08 [2..3]=0 [3]=左/强 [4]=右/弱
 *   [8]=LT 触发 [9]=RT 触发
 * 调用方把它映射到 DualSense 的震动 / 自适应扳机。
 */
typedef void (*gip_output_cb_t)(const uint8_t *data, uint16_t len);

/*
 * 可选：cid=2（Chatpad / 配置 HID 隧道 0x0B）的读写钩子。
 * HID 隧道默认关闭（gip_set_hid_tunnel(1) 才启用）。
 *   build：按 op（0xF7/0xF8/0xF9/0xFB）填充要回给主机的窗口数据，
 *          返回写入 dst 的字节数（<= max_len）。
 *   cmd  ：主机通过 HID SET 写下来的配置（op=0xF6/0xFB，data 为原始负载）。
 */
typedef uint16_t (*gip_cfg_build_fn_t)(uint8_t op, uint8_t *dst, uint16_t max_len);
typedef void (*gip_cfg_cmd_fn_t)(uint8_t op, const uint8_t *data, uint16_t len);

/* 初始化 / 重新初始化。send 与 out 可以为 NULL（对应方向不发/不回调）。 */
void gip_init(gip_send_fn_t send, gip_output_cb_t out);

/* USB 复位（总线复位 / 重新枚举）：清协议状态，但保留 send/out/钩子/UID/电量。 */
void gip_on_usb_reset(void);

/* USB SET_CONFIGURATION 完成：开始 announce 计时。 */
void gip_on_usb_configured(void);

/*
 * 主循环调用，建议 1~10ms 一次。
 * now_ms 为单调递增毫秒计数，由调用方从系统节拍换算（模块内部不读硬件）。
 * 复位后第一次调用会用它作为计时基准。
 */
void gip_tick(uint32_t now_ms);

/* OUT 端点回调，中断上下文调用：只拷贝进环形缓冲，不在中断里解析/发包。 */
void gip_on_out(const uint8_t *data, uint16_t len);

/*
 * 主机已上电（0x05 POWER_MODE / 0x0A WAKEUP / 0x09 RUMBLE）后返回 1，
 * 等价于源工程 gip_powered_on()。用于调用方决定是否开始上报真实输入。
 */
uint8_t gip_is_ready(void);

/* 源工程同名接口，返回 bool 版本。 */
bool gip_powered_on(void);

/*
 * 输入数据注入点：拷入最近一帧控制器状态（格式见 GIP_INPUT_STATE_MIN 注释）。
 * state 为 NULL 或 len < 10 时忽略本次注入。任务上下文调用。
 */
void gip_set_input(const uint8_t *state, uint8_t len);

/*
 * 用调用方提供的状态直接编码一帧 48 字节 GIP 输入报文到 dst
 * （dst 至少 GIP_INPUT_PKT_LEN 字节），返回写入长度；参数非法返回 0。
 * state 为 NULL 时使用 gip_set_input() 最近一帧；都没有则用中性值。
 * 注意：会推进输入序号并更新 Guide 边沿，只能在任务上下文调用。
 */
uint16_t gip_encode_input(const uint8_t *state, uint8_t len, uint8_t *dst);

/* 用模块内保存的状态编码一帧输入报文，返回长度（48）。 */
uint16_t gip_get_input_packet(uint8_t *dst);

/*
 * 控制包待发标志：为 1 时输入流应让出 IN 端点，保证 announce /
 * descriptor 分片 / keepalive 有发送机会（源工程同名接口）。
 */
uint8_t gip_control_pending(void);

/* 下行（喇叭）PCM 每 1ms 的字节数，来自最近一次 FORMAT。0x10 = 192。 */
uint16_t gip_headset_render_pcm_bytes(void);

/*
 * 主机通过 0x08 AUDIO_CTRL VOLUME 下发的音量 / 静音（移植后保存在模块内，
 * 不再直接操作 state_mgr）。vol 为源工程映射到 0x3D~0x64 的值；muted 为 1/0。
 * 任一指针可为 NULL。
 */
void gip_get_headset_volume(uint8_t *vol, uint8_t *muted);

/* 电量：pct 0..100 或 GIP_BATT_LEVEL_UNKNOWN；state 见 GIP_BATT_STATE_*。 */
#define GIP_BATT_LEVEL_UNKNOWN  0xFF
#define GIP_BATT_STATE_COMPLETE 0x02
void gip_set_battery(uint8_t pct, uint8_t state);

/* announce 报文 deviceId 的 3..5 字节（源工程用芯片 ID；默认 0xFF,0xFF,0xFF）。 */
void gip_set_uid(const uint8_t uid[3]);

/* 打开/关闭 cid=2 的 HID 隧道（0x0B）。默认关闭。 */
void gip_set_hid_tunnel(uint8_t enable);

/* 注册 cid=2 HID 隧道的读写钩子（可为 NULL）。 */
void gip_set_cfg_hooks(gip_cfg_build_fn_t build, gip_cfg_cmd_fn_t cmd);

/*
 * 震动调度策略：1 = H42 / 默认手柄档（duration/delay/repeat 调度 + 掩码门控，
 * 源工程出厂默认），0 = Custom 档（立即转发，取消调度）。默认 1。
 */
void gip_set_ffb_h42(uint8_t enable);

/*
 * 只更新时间（毫秒），不跑协议。适用于调用方只想给震动调度提供时间基准、
 * 而暂时不想调用 gip_tick 的场合；正常运行请直接用 gip_tick(now_ms)。
 */
void gip_set_time(uint32_t ms);

#ifdef __cplusplus
}
#endif

#endif /* GIP_H */
