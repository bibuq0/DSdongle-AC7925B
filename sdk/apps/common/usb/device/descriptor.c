/**
 * @file descriptor.c
 * @brief overwrite usb device descriptor
 * @version 1.00
 * @date 2019-05-06
 */

#include "usb/device/usb_stack.h"
#include "usb/device/descriptor.h"
#include "usb/device/uac_audio.h"

#include "app_config.h"

#define LOG_TAG_CONST       USB
#define LOG_TAG             "[USB]"
#define LOG_ERROR_ENABLE
#define LOG_DEBUG_ENABLE
#define LOG_INFO_ENABLE
/* #define LOG_DUMP_ENABLE */
#define LOG_CLI_ENABLE
#include "debug.h"

#if TCFG_USB_SLAVE_ENABLE

static const u8 sDeviceDescriptor[] = { //<Device Descriptor
    USB_DT_DEVICE_SIZE,      // bLength: Size of descriptor
    USB_DT_DEVICE,       // bDescriptorType: Device
#if defined(FUSB_MODE) && FUSB_MODE
    0x10, 0x01,     // bcdUSB: USB 1.1
#elif defined(FUSB_MODE) && (FUSB_MODE ==0 )
    0x00, 0x02,     // bcdUSB: USB 2.0
#else
#error "USB_SPEED_MODE not defined"
#endif
    0x00,       // bDeviceClass: none
    0x00,       // bDeviceSubClass: none
    0x00,       // bDeviceProtocol: none
    EP0_SETUP_LEN,//EP0_LEN,      // bMaxPacketSize0: 8/64 bytes
    0x4C, 0x05,    // idVendor
    0xE6, 0x0C,    // idProduct
    0x00, 0x01,     // bcdDevice: version 1.0
    0x01,       // iManufacturer: Index to string descriptor that contains the string <Your Name> in Unicode
    0x02,       // iProduct: Index to string descriptor that contains the string <Your Product Name> in Unicode
    0x03,       // iSerialNumber: none
    0x01        // bNumConfigurations: 1
};

static const u8 LANGUAGE_STR[] = {
    0x04, 0x03, 0x09, 0x04
};

static const u8 product_string_ds5[] = {
    60,
    USB_DT_STRING,
    // DualSense Wireless Controller
    'D', 0x00,
    'u', 0x00,
    'a', 0x00,
    'l', 0x00,
    'S', 0x00,
    'e', 0x00,
    'n', 0x00,
    's', 0x00,
    'e', 0x00,
    ' ', 0x00,
    'W', 0x00,
    'i', 0x00,
    'r', 0x00,
    'e', 0x00,
    'l', 0x00,
    'e', 0x00,
    's', 0x00,
    's', 0x00,
    ' ', 0x00,
    'C', 0x00,
    'o', 0x00,
    'n', 0x00,
    't', 0x00,
    'r', 0x00,
    'o', 0x00,
    'l', 0x00,
    'l', 0x00,
    'e', 0x00,
    'r', 0x00,
};

/* GIP(Xbox) persona 的产品名：VID/PID 已是 Xbox 的，名字也要一致，
 * 否则 Windows 会显示成 DualSense 手柄。 */
static const u8 product_string_gip[] = {
    50,
    USB_DT_STRING,
    // Xbox Wireless Controller
    'X', 0x00,
    'b', 0x00,
    'o', 0x00,
    'x', 0x00,
    ' ', 0x00,
    'W', 0x00,
    'i', 0x00,
    'r', 0x00,
    'e', 0x00,
    'l', 0x00,
    'e', 0x00,
    's', 0x00,
    's', 0x00,
    ' ', 0x00,
    'C', 0x00,
    'o', 0x00,
    'n', 0x00,
    't', 0x00,
    'r', 0x00,
    'o', 0x00,
    'l', 0x00,
    'l', 0x00,
    'e', 0x00,
    'r', 0x00,
};

/* GIP(Xbox) persona 的厂商名 */
static const u8 manufacture_string_gip[] = {
    20,
    USB_DT_STRING,
    // Microsoft
    'M', 0x00,
    'i', 0x00,
    'c', 0x00,
    'r', 0x00,
    'o', 0x00,
    's', 0x00,
    'o', 0x00,
    'f', 0x00,
    't', 0x00,
};

static const u8 MANUFACTURE_STR[] = {
    62,
    USB_DT_STRING,
    // Sony Interactive Entertainment
    'S', 0x00,
    'o', 0x00,
    'n', 0x00,
    'y', 0x00,
    ' ', 0x00,
    'I', 0x00,
    'n', 0x00,
    't', 0x00,
    'e', 0x00,
    'r', 0x00,
    'a', 0x00,
    'c', 0x00,
    't', 0x00,
    'i', 0x00,
    'v', 0x00,
    'e', 0x00,
    ' ', 0x00,
    'E', 0x00,
    'n', 0x00,
    't', 0x00,
    'e', 0x00,
    'r', 0x00,
    't', 0x00,
    'a', 0x00,
    'i', 0x00,
    'n', 0x00,
    'm', 0x00,
    'e', 0x00,
    'n', 0x00,
    't', 0x00,
};

static const u8 sConfigDescriptor[] = {	//<Config Descriptor
//ConfiguraTIon
    USB_DT_CONFIG_SIZE,    //bLength
    USB_DT_CONFIG,    //DescriptorType : ConfigDescriptor
    0, 0, //TotalLength
    0,//bNumInterfaces: 在set_descriptor函数里面计算
    0x01,    //bConfigurationValue - ID of this configuration
    0x00,    //Unused
#if USB_ROOT2 || USB_SUSPEND_RESUME
    0xA0,    //Attributes:Bus Power remotewakeup
#else
    0x80,    //Attributes:Bus Power
#endif
    50,     //MaxPower * 2ma
};

static const u8 serial_string[] = {
    0x22, 0x03, 0x30, 0x00, 0x30, 0x00, 0x30, 0x00, 0x30, 0x00, 0x36, 0x00, 0x46, 0x00, 0x36, 0x00,
    0x34, 0x00, 0x30, 0x00, 0x39, 0x00, 0x36, 0x00, 0x42, 0x00, 0x32, 0x00, 0x32, 0x00, 0x45, 0x00,
    0x37, 0x00
};

void get_device_descriptor(u8 *ptr, const usb_dev usb_id)
{
    memcpy(ptr, sDeviceDescriptor, USB_DT_DEVICE_SIZE);
    /* P0-2：GIP 形态换 VID/PID/bcdDevice，避免 Windows 复用 054C:0CE6 的
     * usbflags 缓存而跳过 MS OS 描述符查询。*/
    extern u8 ds5_usb_gip_mode;
    if (ds5_usb_gip_mode) {
        ptr[8]  = 0x5E;   /* idVendor  = 0x045E */
        ptr[9]  = 0x04;
        ptr[10] = 0x12;   /* idProduct = 0x0B12 */
        ptr[11] = 0x0B;
        ptr[12] = 0x26;   /* bcdDevice = 0x0526 */
        ptr[13] = 0x05;
    }
    //以下为解决win7同一个ID的设备不加载驱动问题
}

void get_language_str(u8 *ptr)
{
    memcpy(ptr, LANGUAGE_STR, LANGUAGE_STR[0]);
}

void get_manufacture_str(u8 *ptr)
{
    extern u8 ds5_usb_gip_mode;

    if (ds5_usb_gip_mode) {
        memcpy(ptr, manufacture_string_gip, manufacture_string_gip[0]);
        return;
    }
    memcpy(ptr, MANUFACTURE_STR, MANUFACTURE_STR[0]);
}

void get_iserialnumber_str(u8 *ptr)
{
#if USB_ROOT2
    memcpy(ptr, serial_string, serial_string[0]);
#else
    extern __attribute__((weak)) u8 *get_norflash_uuid(u8 id);
    u8 flash_id[16] = {0};
    int i;
    u8 bcd;
    if (get_norflash_uuid && get_norflash_uuid(0)) {
        ptr[0] = 0x22;
        ptr[1] = 0x03;
        memset(&ptr[2], 0, 0x20);
        memcpy(flash_id, get_norflash_uuid(0), 16);
        //take 8 bytes from flash uuid
        for (i = 0; i < 8; i++) {
            bcd = flash_id[i] >> 4;
            if (bcd > 9) {
                bcd = bcd - 0xa + 'A';
            } else {
                bcd = bcd + '0';
            }
            ptr[2 + i * 4] = bcd;
            bcd = flash_id[i] & 0xf;
            if (bcd > 9) {
                bcd = bcd - 0xa + 'A';
            } else {
                bcd = bcd + '0';
            }
            ptr[2 + i * 4 + 2] = bcd;
        }
        /* P0-2：GIP 形态必须换序列号，否则 Windows 复用旧 devnode、跳过 MS OS 握手 */
        extern u8 ds5_usb_gip_mode;
        if (ds5_usb_gip_mode) {
            ptr[2] = 'G';
            ptr[3] = 0;
            ptr[4] = 'I';
            ptr[5] = 0;
            ptr[6] = 'P';
            ptr[7] = 0;
        }
    } else {
        memcpy(ptr, serial_string, serial_string[0]);
    }
#endif
}

#if USB_ROOT2
static const u8 ee_string[] = {0x12, 0x03, 0x4D, 0x00, 0x53, 0x00, 0x46, 0x00, 0x54,
                               0x00, 0x31, 0x00, 0x30, 0x00, 0x30, 0x00, 0x90, 0x00
                              };
void get_string_ee(u8 *ptr)
{
    memcpy(ptr, ee_string, ee_string[0]);
}
#endif

void get_product_str(u8 *ptr)
{
    extern u8 ds5_usb_gip_mode;

    if (ds5_usb_gip_mode) {
        memcpy(ptr, product_string_gip, product_string_gip[0]);
    } else {
        memcpy(ptr, product_string_ds5, product_string_ds5[0]);
    }
}

const u8 *usb_get_config_desc(void)
{
    return sConfigDescriptor;
}

const u8 *usb_get_string_desc(u32 id)
{
    const u8 *pstr = uac_get_string(id);
    if (pstr != NULL) {
        return pstr;
    }
    return NULL;
}

#endif
