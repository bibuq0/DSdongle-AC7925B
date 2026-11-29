#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include "board_config.h"

//*********************************************************************************//
//                                   DEBUG相关配置                                 //
//*********************************************************************************//
/* 回报率档位（编译期选择）：
 *   0 = 250Hz（默认，对齐 BL616）
 *   1 = 500Hz
 *   2 = 1000Hz
 *   3 = 实时（跟随手柄蓝牙上报，实测 750-800Hz）*/
#ifndef DS5_POLL_RATE_DEFAULT
#define DS5_POLL_RATE_DEFAULT                  0
#endif

/* 构建类型总开关：
 *   0 = 日常/调试版：保留启动、连接、异常日志（默认）
 *   1 = release 版：彻底关闭打印（串口安静；出问题只能靠救砖重刷）
 * 只改这一个数字即可在两种固件之间切换。*/
#ifndef DS5_RELEASE_BUILD
#define DS5_RELEASE_BUILD                      0
#endif

#define CONFIG_MPU_DEBUG_ENABLE
// #define CONFIG_RTOS_STACK_CHECK_ENABLE       //是否启用定时检查任务栈
// #define CONFIG_MEM_LEAK_CHECK_ENABLE         //是否启用内存泄漏检查(需要包含mem_leak_test.h头文件)
#if !DS5_RELEASE_BUILD
#define CONFIG_DEBUG_ENABLE                     //打印开关（DS5_RELEASE_BUILD=1 时自动关闭）
#endif
#define CONFIG_EXCEPTION_SAVED_CONTEXT          //保留双核进入异常前的寄存器现场
#define CONFIG_RELEASE_ENABLE
#define CONFIG_CXX_SUPPORT                      //使能C++支持
// #define CONFIG_LZ4_COMPRESS_APP_CODE_ENABLE     //使用LZ4压缩代码

/* GIP persona 开关：1 = Xbox One/Series（GIP）形态——单功能厂商设备 FF/47/D0 + MS OS 1.0
 * XGIP10 + 全速 + 厂商 ISO 音频；0 = 正常 DualSense（UAC2 4ch）形态。
 * 已实测：输入/震动/音频均可用。量产前应改为运行时 persona 切换。
 *
 * 现状（2026-11）：GIP 形态除"麦克风上行"外全部就绪；本 SDK 的 usb_g_iso_write()
 * 对非音频类 ISO IN 端点会内部除零（详见 doc/jieli_iso_in_question.md），
 * 故暂时关闭 GIP，回到 DualSense 形态开发，麦克风改走 UAC2 麦克风通道。*/
#define DS5_GIP_PROBE                           0


//*********************************************************************************//
//                                   Demo例程使能                                  //
//*********************************************************************************//
// #define USE_ADC_TEST_DEMO
// #define USE_CAN_TEST_DEMO
// #define USE_DMA_TEST_DEMO
// #define USE_FLASH_API_TEST_DEMO
// #define USE_FLASH_OPT_TEST_DEMO
// #define USE_FLASH_REGISTER_TEST_DEMO
// #define USE_FLASH_SYSCFG_TEST_DEMO
// #define USE_FLASH_USER_TEST_DEMO
// #define USE_GPCNT_TEST_DEMO
// #define USE_GPCRC_TEST_DEMO
// #define USE_GPIO_TEST_DEMO
// #define USE_IIC_TEST_DEMO
// #define USE_PWM_TEST_DEMO
// #define USE_RTC_TEST_DEMO
// #define USE_SPI_MASTER_TEST_DEMO
// #define USE_SPI_SLAVE_TEST_DEMO
// #define USE_TIMER_TEST1_DEMO
// #define USE_TIMER_CAPTURE_TEST
// #define USE_UART_DEVICE_TEST_DEMO
// #define USE_WDT_TEST_DEMO
// #define USE_LEDC_TEST_DEMO
// #define USE_SPI_SIMULATE_EXP_UART_TEST_DEMO

// #define USE_BENCHMARK_TEST


//*********************************************************************************//
//                                   CAN配置                                       //
//*********************************************************************************//
#ifdef USE_CAN_TEST_DEMO
#define TCFG_CAN_ENABLE                     1
#define TCFG_CANOPEN_ENABLE                 0//TCFG_CAN_ENABLE
#define TCFG_CAN_MODE                       1 //enhanced can
#define TCFG_CAN_RX_IO                      IO_PORTC_01
#define TCFG_CAN_TX_IO                      IO_PORTC_02
#define TCFG_CAN_STM_ENABLE                 0
#define TCFG_CAN_LOM_ENABLE                 0
#define TCFG_CAN_BAUD_BRP                   3
#define TCFG_CAN_BAUD_SJW                   3
#define TCFG_CAN_BAUD_SAM                   1
#define TCFG_CAN_BAUD_PTS_PBS1              2
#define TCFG_CAN_BAUD_PBS2                  1
#if TCFG_CAN_MODE == 1 //enhanced can
#define TCFG_CAN_FILTER_MODE                1
#define TCFG_CAN_FILTER_ACC_ID0             0x1FFFFFFF
#define TCFG_CAN_FILTER_ACC_ID1             0x10FFFFFF
#define TCFG_CAN_FILTER_ACC_RTR0            1
#define TCFG_CAN_FILTER_ACC_RTR1            0
#define TCFG_CAN_FILTER_MASK_ID0            0xFFFFFFFF
#define TCFG_CAN_FILTER_MASK_ID1            0xFFFFFFFF
#define TCFG_CAN_FILTER_MASK_RTR0           1
#define TCFG_CAN_FILTER_MASK_RTR1           1
#else
#define TCFG_CAN_FILTER_MODE                2
#define TCFG_CAN_FILTER_ACC_ID0             0x654
#define TCFG_CAN_FILTER_MASK_ID0            0xFF
#endif // TCFG_CAN_MODE
#endif // USE_CAN_TEST_DEMO


//*********************************************************************************//
//                                  GPCNT配置                                      //
//*********************************************************************************//
#ifdef USE_GPCNT_TEST_DEMO
#define TCFG_GPCNT_ENABLE                   1
#define TCFG_GPCNT_INPUT_IO                 IO_PORTA_04
#define TCFG_GPCNT_GSS_CLK_SOURCE           GPCNT_GSS_CSS_PLL_96M
#define TCFG_GPCNT_CSS_CLK_SOURCE           GPCNT_GSS_CSS_INPUT_CAP_MUX
#define TCFG_GPCNT_GSS_CYCLE                15
#endif // USE_GPCNT_TEST_DEMO


//*********************************************************************************//
//                                   IIC配置                                       //
//*********************************************************************************//
#ifdef USE_IIC_TEST_DEMO
/* IIC0为增强型IIC */
#define TCFG_IIC_ENABLE                     1
#define TCFG_HW_IIC0_ROLE                   IIC_ROLE_MASTER
#define TCFG_HW_IIC0_HD_LEVEL               GPIO_DRIVE_STRENGTH_2p5mA
#define TCFG_HW_IIC0_SCL_IO                 IO_PORTA_04
#define TCFG_HW_IIC0_SDA_IO                 IO_PORTA_05
#define TCFG_HW_IIC0_IRQ_ENABLE             0
#define TCFG_HW_IIC0_BAUDRATE               100000
#define TCFG_HW_IIC0_SLAVE_ADDR             0x86
#define TCFG_HW_IIC0_STRETCH_DISABLE        0

/* IIC1为普通型IIC */
#define TCFG_HW_IIC1_HD_LEVEL               GPIO_DRIVE_STRENGTH_2p5mA
#define TCFG_HW_IIC1_SCL_IO                 IO_PORTA_06
#define TCFG_HW_IIC1_SDA_IO                 IO_PORTA_07
#define TCFG_HW_IIC1_BAUDRATE               100000

/* 软件IIC */
#define TCFG_SW_IIC2_HD_LEVEL               GPIO_DRIVE_STRENGTH_2p5mA
#define TCFG_SW_IIC2_SCL_IO                 IO_PORTA_06
#define TCFG_SW_IIC2_SDA_IO                 IO_PORTA_07
#define TCFG_SW_IIC2_DELAY                  80
#define TCFG_SW_IIC2_BYTE_GAP_TIME          300
#endif // USE_IIC_TEST_DEMO


//*********************************************************************************//
//                                  PWM配置                                      //
//*********************************************************************************//
#ifdef USE_PWM_TEST_DEMO
#define TCFG_PWM1_ENABLE                    1
#define TCFG_PWM1_TIMER_PWM_REMAP_IO        { IO_PORTA_04/*PWM2*/, -1/*PWM3*/, -1/*PWM4*/, -1/*PWM5*/, }
#define TCFG_PWM1_MCPWM_REMAP_IO            {\
                                                -1/*MCPWM0H*/, -1/*MCPWM1H*/, -1/*MCPWM2H*/, -1/*MCPWM3H*/,\
                                                -1/*MCPWM0L*/, -1/*MCPWM1L*/, -1/*MCPWM2L*/, -1/*MCPWM3L*/,\
                                            }
#define TCFG_PWM1_CH_MAPPING                PWM_TIMER2_OPCH
#define TCFG_PWM1_FREQUENCY                 2000000
#define TCFG_PWM1_DUTY                      50
#define TCFG_PWM1_DECIMAL_POINT             0   //占空比小数点精度位: 0<freq<=4K,point_bit=2;4K<freq<=40K,point_bit=1; freq>40K,point_bit=0;
#endif // USE_PWM_TEST_DEM


//*********************************************************************************//
//                                  RTC配置                                        //
//*********************************************************************************//
#ifdef USE_RTC_TEST_DEMO
#define TCFG_RTC_ENABLE                     1
#define TCFG_RTC_CLK_SEL                    CLK_SEL_32K
#define TCFG_RTC_X32XS_LEVEL                X32XS_LEVEL_1
#endif // USE_RTC_TEST_DEMO


//*********************************************************************************//
//                                  SPI配置                                        //
//*********************************************************************************//
#if defined(USE_SPI_MASTER_TEST_DEMO) || defined(USE_SPI_SIMULATE_EXP_UART_TEST_DEMO)
#define TCFG_SPI1_ENABLE                    1
#define TCFG_SPI1_CS_IO                     -1
#define TCFG_SPI1_CLK_IO                    IO_PORTA_04
#define TCFG_SPI1_DO_IO                     IO_PORTA_05
#define TCFG_SPI1_DI_IO                     IO_PORTA_06
#define TCFG_SPI1_D2_IO                     -1 // IO_PORTA_07
#define TCFG_SPI1_D3_IO                     -1 // IO_PORTA_08
#define TCFG_SPI1_BAUDRATE                  10000000
#define TCFG_SPI1_HD_LEVEL                  0
#define TCFG_SPI1_MODE                      SPI_STD_MODE
#define TCFG_SPI1_ATTR                      SPI_SCLK_L_UPL_SMPH
#define TCFG_SPI1_ROLE                      SPI_MODE_MASTER
#endif // USE_SPI_MASTER_TEST_DEMO

#ifdef USE_SPI_SLAVE_TEST_DEMO
#define TCFG_SPI2_ENABLE                    1
#define TCFG_SPI2_CS_IO                     -1
#define TCFG_SPI2_CLK_IO                    IO_PORTA_04
#define TCFG_SPI2_DO_IO                     IO_PORTA_05
#define TCFG_SPI2_DI_IO                     IO_PORTA_06
#define TCFG_SPI2_D2_IO                     -1 // IO_PORTA_07
#define TCFG_SPI2_D3_IO                     -1 // IO_PORTA_08
#define TCFG_SPI2_BAUDRATE                  10000000
#define TCFG_SPI2_HD_LEVEL                  0
#define TCFG_SPI2_MODE                      SPI_STD_MODE
#define TCFG_SPI2_ATTR                      SPI_SCLK_L_UPL_SMPH
#define TCFG_SPI2_ROLE                      SPI_MODE_SLAVE
#endif // USE_SPI_SLAVE_TEST_DEMO


//*********************************************************************************//
//                                  UART配置                                        //
//*********************************************************************************//
#ifdef USE_UART_DEVICE_TEST_DEMO
#define TCFG_UART2_ENABLE                   1
#define TCFG_UART2_TX_IO                    IO_PORTA_06
#define TCFG_UART2_RX_IO                    IO_PORTA_07
#define TCFG_UART2_BAUDRATE                 1000000
#define TCFG_UART2_FLOW_CTL_ENABLE          1
#define TCFG_UART2_RTS_HW_ENABLE            0
#define TCFG_UART2_RTS_RX_THRESH            80
#define TCFG_UART2_MAX_CONTINUE_RECV_CNT    1024
#define TCFG_UART2_RTS_IO                   IO_PORTA_05
#define TCFG_UART2_CTS_IO                   IO_PORTA_04
#define TCFG_UART2_RTS_IDLE_LEVEL           0
#define TCFG_UART2_CTS_IDLE_LEVEL           0
#define TCFG_UART2_PARITY                   UART_PARITY_DISABLE
#endif // USE_UART_DEVICE_TEST_DEMO


//*********************************************************************************//
//                                  LEDC配置                                        //
//*********************************************************************************//
#ifdef USE_LEDC_TEST_DEMO
#define TCFG_LEDC1_ENABLE                   1
#define TCFG_LEDC1_PORT                     IO_PORTA_04
#define TCFG_LEDC1_IDLE_LEVEL               LEDC_IDLE_LEVEL_L
#define TCFG_LEDC1_OUT_INV                  LEDC_OUT_INV_NREV
#define TCFG_LEDC1_BIT_INV                  LEDC_BIT_INV_8BIT
#define TCFG_LEDC1_TIME_BASE                LEDC_TIME_BASE_42NS
#define TCFG_LEDC1_T1H_CNT                  24
#define TCFG_LEDC1_T1L_CNT                  7
#define TCFG_LEDC1_T0H_CNT                  7
#define TCFG_LEDC1_T0L_CNT                  24
#define TCFG_LEDC1_RST_TIME_CNT             20000
#endif // USE_LEDC_TEST_DEMO

//*********************************************************************************//
//                    经典蓝牙手柄主机配置（不含 BLE/TWS）                   //
//*********************************************************************************//
#ifdef CONFIG_BT_ENABLE

#define TCFG_BT_MODE                            BT_NORMAL

/* 手柄是经典蓝牙 HID 设备；本机需要主动 Inquiry/Page，因此保留 emitter 主机能力。 */
#define TCFG_POWER_ON_ENABLE_EMITTER            1
#define TCFG_USER_EMITTER_ENABLE                1
#define TCFG_BT_EMITTER_AUDIO_ENABLE            0
#define TCFG_USER_BT_CLASSIC_ENABLE             1
#define TCFG_BT_DUAL_CONN_ENABLE                0

/* 明确关闭 BLE、LE Audio 和 TWS。 */
#define TCFG_POWER_ON_ENABLE_BLE                0
#define TCFG_USER_BLE_ENABLE                    0
#define TCFG_TRANS_MULTI_BLE_SLAVE_NUMS         0
#define TCFG_TRANS_MULTI_BLE_MASTER_NUMS        0
#define TCFG_LE_AUDIO_APP_CONFIG                0
#define TCFG_USER_TWS_ENABLE                    0
#define TCFG_LOCAL_TWS_ENABLE                   0
#define TCFG_TWS_AUTO_ROLE_SWITCH_ENABLE        0
#define TCFG_TWS_POWER_BALANCE_ENABLE           0

/* 为后续 HID Host 保留 Classic 基础链路，不注册本地音频/串口/HID Device Profile。 */
#define TCFG_BT_SUPPORT_PROFILE_SPP             0
#define TCFG_BT_SUPPORT_PROFILE_HFP             0
#define TCFG_BT_SUPPORT_PROFILE_A2DP            0
#define TCFG_BT_SUPPORT_PROFILE_AVCTP           0
#define TCFG_BT_SUPPORT_PROFILE_HID             0
#define TCFG_BT_SUPPORT_PROFILE_PNP             0
#define TCFG_BT_SUPPORT_PROFILE_PBAP            0
#define TCFG_BT_SUPPORT_PROFILE_PAN             0
#define TCFG_BT_SUPPORT_PROFILE_MAP             0
#define TCFG_BT_SUPPORT_PROFILE_HFP_AG          0
#define TCFG_BT_SUPPORT_PROFILE_BIP             0
#define TCFG_BT_SUPPORT_PROFILE_OPP             0
#define TCFG_BT_SUPPORT_PROFILE_IAP             0
#define TCFG_BT_SUPPORT_PROFILE_HSP             0
#define TCFG_BT_PROFILE_HID_CHANGE_DESCRIPTOR   0

#define TCFG_BT_SUPPORT_AAC                     0
#define TCFG_BT_SUPPORT_MSBC                    0
#define TCFG_BT_SUPPORT_LDAC                    0
#define TCFG_BT_SUPPORT_LHDC                    0
#define TCFG_BT_SUPPORT_LHDC_V5                 0
#define TCFG_BT_SUPPORT_MUSIC_VOL_SYNC          0
#define TCFG_BT_VOL_SYNC_ENABLE                 0
#define TCFG_SUPPORT_DUAL_A2DP_SOURCE           0

/* 关闭测试和第三方 BLE 协议选项。 */
#define TCFG_BT_BQB_PROFILE_TEST_ENABLE         0
#define TCFG_RF_FCC_TEST_ENABLE                 0
#define TCFG_RF_PRODUCT_TEST_ENABLE             0
#define THIRD_PARTY_PROTOCOLS_SEL               0
#define RCSP_MODE                               0

#endif

#ifdef CONFIG_RELEASE_ENABLE
#define LIB_DEBUG    0
#else
#define LIB_DEBUG    1
#endif
#define CONFIG_DEBUG_LIB(x)         (x & LIB_DEBUG)

/* 临时排查 HID Control pending：打开 btctrler 的 [LMP] 日志，便于和 AC701N 的日志逐行对比。定位完删除。 */
// #define DS5_DEBUG_LMP


#endif ///< APP_CONFIG_H

/* 无操作定时断开手柄（对齐 BL616 的 config.inactive_time，默认 30 分钟）。
 * 0 = 关闭。判定条件与 BL616 has_user_activity() 一致：摇杆偏离中位、
 * 扳机 >5、任意按键按下。音频流活跃时不计时。*/
#ifndef DS5_INACTIVE_MINUTES
#define DS5_INACTIVE_MINUTES   30
#endif

/* 实验：开机 15 秒后做一次"正确端口"的 USB 停/起（usb_pause(1)+usb_start(1,0)），
 * 验证 USB 栈原地重枚举是否可行（7f06ee6 的快速切模式方案基础）。*/
#ifndef DS5_TEST_USB_REINIT
#define DS5_TEST_USB_REINIT     0
#endif
#ifndef DS5_TEST_USB_REINIT_MS
#define DS5_TEST_USB_REINIT_MS  15000
#endif

/* DS 模式也走全速：与 GIP 同速后，切模式可以只重枚举 USB（不整机复位）。*/
#ifndef DS5_FORCE_FS
#define DS5_FORCE_FS   1
#endif
