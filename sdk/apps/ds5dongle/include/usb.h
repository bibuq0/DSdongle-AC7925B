//
// Created by awalol on 2026/9/28.
//

#ifndef SDK_USB_H
#define SDK_USB_H

int usb_audio_event_handler(void *evt);

/* 调试接口：HUSB 全速切换探针（GIP persona 用，量产前可移除） */
void ds5_usb_fs_probe(u32 mode);
void ds5_usb_fs_report(void);
void ds5_usb_fs_autostart(void);
void ds5_usb_cmd(u8 c);
void ds5_usb_autostart(void);

#endif //SDK_USB_H
