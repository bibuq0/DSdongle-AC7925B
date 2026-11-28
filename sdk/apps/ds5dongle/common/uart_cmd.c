#include "system/includes.h"
#include "app_config.h"
#include "device/uart.h"
#include "uart_cmd.h"
#include "bt.h"
#include "usb.h"
#include "usb/device/usb_stack.h"

#define LOG_TAG             "[UART_CMD]"
#define LOG_ERROR_ENABLE
#define LOG_WARN_ENABLE
#define LOG_INFO_ENABLE
#define LOG_DEBUG_ENABLE

#define UART_CMD_HB_LOG     0    /* 心跳日志同样会打断音频，默认 0 */
#include "debug.h"
#include "ds5_usb.h"

extern void go_mask_usb_updata(void);

static volatile u32 uart_rx_bytes;
static volatile u32 uart_cmd_cnt;
static u16 uart_hb_timer;

static void uart_hb_tick(void *priv)
{
    (void)priv;
    /* 串口打印会占用数毫秒，实测会打断音频（39 gap 30ms 紧跟在 HB 日志后）。
     * 默认关闭；需要排查时再打开。*/
#if UART_CMD_HB_LOG
    log_info("HB rx_bytes=%u cmds=%u", (unsigned)uart_rx_bytes, (unsigned)uart_cmd_cnt);
#endif
}


static void cmd_update_enter(void)
{
    puts("UART UPDATE command received");
    go_mask_usb_updata();
}

static void cmd_usb_start(void)
{
    usb_start(1,0);
}

/* 回报率档位：1=250Hz 2=500Hz 3=1000Hz 4=实时(跟随手柄 BT 上报) */
static void cmd_rate_250(void)  { ds5_usb_set_poll_rate(0); }
static void cmd_rate_500(void)  { ds5_usb_set_poll_rate(1); }
static void cmd_rate_1000(void) { ds5_usb_set_poll_rate(2); }
static void cmd_rate_real(void) { ds5_usb_set_poll_rate(3); }

static void uart_cmd_post(void (*callback)(void))
{
    int msg[] = {(int)callback, 0};
    int err = os_taskq_post_type("app_core", Q_CALLBACK, ARRAY_SIZE(msg), msg);
    if (err) {
        printf("UART command queue failed: %d\n", err);
    }
}

static void uart_cmd_rx_callback(u8 *packet, u32 size)
{
    u32 i;

    uart_rx_bytes += size;
    log_info("RX size=%u first=0x%02x", (unsigned)size, size ? (unsigned)packet[0] : 0);

    for (i = 0; i < size; i++) {
        switch (packet[i]) {
        case 'U':
            uart_cmd_cnt++;
            uart_cmd_post(cmd_update_enter);
            break;
        case 'S':
            uart_cmd_cnt++;
            uart_cmd_post(cmd_usb_start);
            break;
        case 'I':
            uart_cmd_cnt++;
            uart_cmd_post(bt_start_inquiry);
            break;
        case '1':   /* 250 Hz */
            uart_cmd_cnt++;
            uart_cmd_post(cmd_rate_250);
            break;
        case '2':   /* 500 Hz */
            uart_cmd_cnt++;
            uart_cmd_post(cmd_rate_500);
            break;
        case '3':   /* 1000 Hz */
            uart_cmd_cnt++;
            uart_cmd_post(cmd_rate_1000);
            break;
        case '4':   /* 实时 */
            uart_cmd_cnt++;
            uart_cmd_post(cmd_rate_real);
            break;
        default:
            log_info("RX unknown 0x%02x", (unsigned)packet[i]);
            break;
        }
    }
}

/* AC792 uses the UART device API instead of uart_db_regiest_recieve_callback.
 * UART0 shares the board's debug port; commands use its configured RX pin. */
#if TCFG_UART0_ENABLE
static u8 uart_cmd_rx_buf[1024] __attribute__((aligned(32)));
static bool uart_cmd_started;

static void uart_cmd_task(void *priv)
{
    (void)priv;
    u8 packet[64];
    int ret;

    log_info("task start");
    void *hdl = dev_open("uart0", NULL);
    if (!hdl) {
        log_error("open uart0 failed");
        uart_cmd_started = false;
        return;
    }
    log_info("uart0 opened, hdl=%p", hdl);

    ret = dev_ioctl(hdl, IOCTL_UART_SET_CIRCULAR_BUFF_ADDR, (u32)uart_cmd_rx_buf);
    log_info("ioctl buf addr ret=%d", ret);
    ret = dev_ioctl(hdl, IOCTL_UART_SET_CIRCULAR_BUFF_LENTH, sizeof(uart_cmd_rx_buf));
    log_info("ioctl buf len ret=%d", ret);
    ret = dev_ioctl(hdl, IOCTL_UART_SET_RECV_BLOCK, 1);
    log_info("ioctl recv block ret=%d", ret);
    ret = dev_ioctl(hdl, IOCTL_UART_SET_RECV_TIMEOUT, 1000);
    log_info("ioctl recv timeout ret=%d", ret);
    ret = dev_ioctl(hdl, IOCTL_UART_START, 0);
    log_info("ioctl start ret=%d", ret);

    log_info("UART commands ready: U=update I=inquiry S=usb P=query");
    while (1) {
        int len = dev_read(hdl, packet, sizeof(packet));
        if (len > 0) {
            uart_cmd_rx_callback(packet, len);
        } else if (len == UART_CIRCULAR_BUFFER_WRITE_OVERLAY) {
            log_warn("RX overflow");
            dev_ioctl(hdl, IOCTL_UART_FLUSH, 0);
        } else if (len != UART_RECV_TIMEOUT) {
            log_error("read failed: %d", len);
            os_time_dly(10);
        }
    }
}
#endif

void uart_cmd_init(void)
{
#if TCFG_UART0_ENABLE
    if (uart_cmd_started) {
        return;
    }
    uart_cmd_started = true;
    log_info("init, uart0 enable=%d", TCFG_UART0_ENABLE);
    /* 注意：dev_open("uart0") + IOCTL_UART_START 会接管 dlog 的 UART0，导致所有日志消失。
     * 串口命令通道暂时停用，命令改走 USB HID OUT（见 ds5_usb_interrupt）。 */
    if (0) {
        int err = os_task_create(uart_cmd_task, NULL, 10, 1024, 0, "uart_cmd");
        log_info("task create ret=%d", err);
        if (err) {
            uart_cmd_started = false;
        }
    }
    if (!uart_hb_timer) {
        uart_hb_timer = sys_timer_add(NULL, uart_hb_tick, 2000);
        log_info("hb timer=%d", uart_hb_timer);
    }
#else
    log_info("uart0 disabled");
#endif
}
