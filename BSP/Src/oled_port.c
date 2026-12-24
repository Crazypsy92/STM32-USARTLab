/**
 * @file    oled_port.c
 * @brief   OLED 移植层实现（STM32F1 + LL 库，经 i2c_interface 访问总线）
 * @details 换 MCU 时保留 oled_port.h 的接口，重写本文件即可。
 *          注意：i2c_interface.c/h 是 STM32F1 的总线适配层，
 *          换平台时需一并替换为对应平台的 I2C 实现。
 */
#include "oled_port.h"
#include "i2c_interface.h"
#include <string.h>

/* ================================================================================== */
/* 板级配置（按实际硬件修改）                                         */
/* ================================================================================== */

#define OLED_I2C_PORT           GPIOB           /* SCL/SDA 所在 GPIO 端口 */
#define OLED_I2C_SCL_PIN        LL_GPIO_PIN_10  /* SCL */
#define OLED_I2C_SDA_PIN        LL_GPIO_PIN_11  /* SDA */

#define OLED_I2C_PERIPH         I2C2            /* 硬件 IIC 外设 */
#define OLED_I2C_CLK_SPEED      400000U         /* 硬件 IIC 速率 */

/* SSD1306 7 位从机地址（底层发送时左移一位得到 0x78） */
#define OLED_I2C_DEV_ADDR       0x3C

/* SSD1306 控制字节：Co=0, D/C#=0 命令 / D/C#=1 数据 */
#define OLED_CTRL_CMD           0x00
#define OLED_CTRL_DATA          0x40

/* 最大一帧：1 字节控制 + 128 字节数据 */
#define OLED_PORT_BUF_SIZE      129U

/* ================================================================================== */
/* 内部变量                                                           */
/* ================================================================================== */

static I2C_Device s_i2c;
static uint8_t s_buf[OLED_PORT_BUF_SIZE];

/* ================================================================================== */
/* 移植接口实现                                                       */
/* ================================================================================== */

void OLED_PortInit(void)
{
#if OLED_I2C_BACKEND_SOFT
    s_i2c = I2C_CreateSoftwareDevice(I2C_MODE_NON_MEM, I2C_ADDR_7BIT,
                                     OLED_I2C_PORT, OLED_I2C_SCL_PIN,
                                     OLED_I2C_PORT, OLED_I2C_SDA_PIN);
#else
    s_i2c = I2C_CreateHardwareDevice(OLED_I2C_PERIPH, OLED_I2C_CLK_SPEED,
                                     I2C_MODE_NON_MEM, I2C_ADDR_7BIT,
                                     OLED_I2C_PORT, OLED_I2C_SCL_PIN,
                                     OLED_I2C_PORT, OLED_I2C_SDA_PIN,
                                     0, NULL, 0, 0);
#endif
    s_i2c.init(&s_i2c);
}

/**
 * @brief 发送一帧：控制字节 + 数据
 * @param ctrl 控制字节（0x00 命令 / 0x40 数据）
 * @return OLED_PORT_OK 成功，OLED_PORT_ERROR 失败
 */
static OLED_PortResult OLED_PortSend(uint8_t ctrl, const uint8_t *data, uint16_t len)
{
    if (data == NULL || len == 0U || (uint16_t)(len + 1U) > OLED_PORT_BUF_SIZE) {
        return OLED_PORT_ERROR;
    }
    if (s_i2c.write == NULL) {
        return OLED_PORT_ERROR;
    }

    s_buf[0] = ctrl;
    memcpy(&s_buf[1], data, len);

    s_i2c.comm_mode = I2C_MODE_NON_MEM;
    I2C_Result result = s_i2c.write(&s_i2c, OLED_I2C_DEV_ADDR, 0,
                                    s_buf, (uint16_t)(len + 1U));

    return (result == I2C_OK) ? OLED_PORT_OK : OLED_PORT_ERROR;
}

OLED_PortResult OLED_PortWriteCmd(uint8_t cmd)
{
    return OLED_PortSend(OLED_CTRL_CMD, &cmd, 1);
}

OLED_PortResult OLED_PortWriteData(const uint8_t *data, uint16_t len)
{
    return OLED_PortSend(OLED_CTRL_DATA, data, len);
}
