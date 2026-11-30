#include "app_config.h"
#include "system/includes.h"
#include "app_core.h"
#include "bt.h"
#include "device_event.h"
#include "uart_cmd.h"
#include "event/key_event.h"
#include "asm/power_interface.h"
#include "usb.h"

/*中断列表 */
const struct irq_info irq_info_table[] = {
    //中断号   //优先级0-7   //注册的cpu(0或1)
#if CPU_CORE_NUM == 1
    { IRQ_SOFT5_IDX,      6,   0    }, //此中断强制注册到cpu0
    { IRQ_SOFT4_IDX,      6,   1    }, //此中断强制注册到cpu1
    { -2,     	         -2,  -2    }, //如果加入了该行, 那么只有该行之前的中断注册到对应核, 其他所有中断强制注册到CPU0
#endif

    { -1,     -1,   -1    },
};

/*任务列表 */
const struct task_info task_info_table[] = {
    {"app_core",            15,     2048,	  1024 },
    {"sys_event",           29,     512,	   0 },
    {"systimer",            14,     256, 	   0 },
    {"sys_timer",            9,     512,	  128 },
    {"btencry",             14,     512,      128 },
    {"btctrler",            19,     512,      384 },
    {"btstack",             18,     768,      384 },
    {"hid_report",           8,     512,        0, NULL, 1 },
    {"audio_src",           12,     1024,        0, NULL, 2 },
    {"audio_opus",          11,     10240,        0, NULL, 2 },   /* 回退：编码若高于 audio_src 会把 USB 收数饿死（in 47712->38600 fr/s） */
    {"mic_proc",            10,     4096,        0, NULL, 2 },
    /* GIP 输入上报：任务必须在表里登记，否则 task_create 静默失败 */
    {"gip_input",            9,      512,        0, NULL, 1 },

    {0, 0, 0, 0, 0},
};


void ds5_bt_clear_bonds(void);

static int key_long(struct key_event *key)
{
    switch (key->value) {
    case KEY_POWER:
        printf("KEY_POWER LONG\n");
        extern void go_mask_usb_updata(void);
        go_mask_usb_updata();
        break;
    default:
        break;
    }
    return false;
}

static int key_click(struct key_event *key)
{
    switch (key->value) {
    case KEY_POWER:
        printf("KEY_POWER\n");
        /* 短按：显式发起配对（inquiry 窗口）。新手柄须先进入 PS+Share 可发现状态。*/
        bt_start_pairing();
        break;
    default:
        break;
    }
    return false;
}

static int key_event_handler(struct key_event *key)
{
    switch (key->action) {
    case KEY_EVENT_CLICK:
        key_click(key);
        break;
    case KEY_EVENT_DOUBLE_CLICK:
        /* 对齐 BL616 的"清所有配对"：擦 VM 后复位，手柄用 PS+Create 重配 */
        if (key->value == KEY_POWER) {
            ds5_bt_clear_bonds();
        }
        break;
    case KEY_EVENT_TRIPLE_CLICK:
        break;
    case KEY_EVENT_LONG:
        key_long(key);
        break;
    case KEY_EVENT_HOLD:
        break;
    case KEY_EVENT_UP:
        break;
    default:
        break;
    }

    return TRUE;
}


/*
 * 默认的系统事件处理函数
 * 当所有活动的app的事件处理函数都返回false时此函数会被调用
 */
void app_default_event_handler(struct sys_event *event)
{
    switch (event->type) {
    case SYS_KEY_EVENT:
        key_event_handler((struct key_event *)event->payload);
        break;
    case SYS_TOUCH_EVENT:
        break;
    case SYS_DEVICE_EVENT:
        if (event->from == DEVICE_EVENT_FROM_UAC) {
            usb_audio_event_handler((struct device_event *)event->payload);
        }
        break;
    case SYS_NET_EVENT:
        break;
    case SYS_BT_EVENT:
        break;
    default:
        ASSERT(0, "unknow event type: %s\n", __func__);
        break;
    }
}

static void ds5dongle_task(void *p)
{
    while (1) {
        msleep(1000);
        printf("Hello DS5-Dongle!\n");
    }
}

/*
 * 应用程序主函数
 */
void app_main(void)
{
    printf("\n\n\n ------------ds5dongle run %s %s-------------\n\n\n", __DATE__, __TIME__);
    printf("[DS5]inactive timeout = %d min (0=off)\n", DS5_INACTIVE_MINUTES);

    /* 上一次切模式的目标存在 RTC 域：趁现在（USB/GIP/音频都没起）
     * 安全地写回 NV。GIP 档下直接写 flash 会卡死系统，所以切模式当年
     * 只写 RTC，到这里才落盘。*/
    {
        extern void ds5_mode_boot_apply(void);
        ds5_mode_boot_apply();
    }

    struct intent it;
    init_intent(&it);
    it.name = "bt";
    start_app(&it);
    uart_cmd_init();
    /* USB 不在这里枚举：等手柄连上（ds5_on_connected）后再 usb_start()，
     * 与 BL616 的 USB gating 一致，避免主机在手柄就绪前打开音频流。*/

}
