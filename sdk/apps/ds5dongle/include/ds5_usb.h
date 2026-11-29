//
// Created by awalol on 2026/9/30.
//

#ifndef SDK_DS5_USB_H
#define SDK_DS5_USB_H

#include "usb/device/usb_stack.h"

void ds5_usb_init();
void ds5_usb_tx_done(void);
void ds5_usb_get_report(u8 *buf, u32 len);
void ds5_usb_set_report(u8 *buf, u32 len);
void ds5_usb_interrupt(u8 *buf, u32 len);

void ds5_usb_input_dirty(void);   /* 收到新输入时调用：置“有新数据”标志 */

void ds5_usb_stealth_reset(void);   /* USB 枚举后重新开始“吞初始帧”*/

/* 回报率档位：0=250Hz 1=500Hz 2=1000Hz 3=实时(跟随手柄 BT 上报) */
void ds5_usb_set_poll_rate(u8 mode);

/* SOF 回调：回报率节拍的真实时间基（usb_start 里注册） */
void ds5_usb_sof_handler(struct usb_device_t *usb_device, u32 ep, u32 frame);

void ds5_usb_gip_input_kick(void);   /* GIP：手柄来帧即上报 */

void ds5_usb_hid_set_suspended(u8 on);

#endif //SDK_DS5_USB_H
