/**
 * @file    i2c_interface.h
 * @brief   抽象 I2C 设备接口层头文件 (支持 软件/硬件/DMA)
 * @details 提供了统一的 I2C 操作接口，屏蔽底层硬件差异，支持动态切换配置
 * @author  西伯利亚小菜狗
 * @version 1.0
 * @date    2025-12-13
 */

#ifndef __I2C_INTERFACE_H__
#define __I2C_INTERFACE_H__

#include "main.h"
#include <stdint.h>
#include <stddef.h>
#include "stm32f1xx_ll_i2c.h"

/* ============================================== */
/* 驱动模块裁剪开关                  */
/* ============================================== */

// 设置为 1 启用硬件 I2C 代码，0 则完全不编译
#define ENABLE_HW_I2C    1

// 设置为 1 启用软件模拟 I2C 代码，0 则完全不编译
#define ENABLE_SW_I2C    1

/* 软件 I2C 半周期延时（us）：5us 约 100kHz，2us 约 250kHz
   引脚上拉较弱时应保持 5us，避免时序过快导致通信失败 */
#ifndef I2C_SW_DELAY_US
#define I2C_SW_DELAY_US  1
#endif

/* ============================================== */
/* 注：OLED 的引脚 / 外设 / 从机地址等板级配置 */
/*     已移至 oled_port.c 顶部，本文件只保留通用 I2C 抽象 */
/* ============================================== */

/**
 * @defgroup I2C_Exported_Constants I2C 导出常量
 * @{
 */
#define I2C_NO_MEM_ADDR 0xFFFF  /**< 特殊值：表示无需发送内存地址 */
/** @} */

/**
 * @brief I2C 操作结果枚举
 */
typedef enum {
    I2C_OK = 0,             /**< 操作成功 */
    I2C_ERROR_BUSY,         /**< 总线或 DMA 忙 */
    I2C_ERROR_TIMEOUT,      /**< 等待超时 */
    I2C_ERROR_ACK,          /**< 未收到 ACK 应答 */
    I2C_ERROR_OTHER         /**< 其他未知错误 */
} I2C_Result;

/**
 * @brief I2C 通信模式枚举
 */
typedef enum {
    I2C_MODE_MEM = 0,       /**< 内存模式：读写数据前需发送寄存器/内存地址 (如 EEPROM, MPU6050) */
    I2C_MODE_NON_MEM,       /**< 流模式：直接读写数据，无寄存器地址 (如 OLED) */
} I2C_CommMode;

/**
 * @brief I2C 设备地址位宽枚举
 */
typedef enum {
    I2C_ADDR_7BIT = 0,      /**< 7位从机地址 (最常用) */
    I2C_ADDR_10BIT,         /**< 10位从机地址 */
} I2C_AddrMode;

/**
 * @brief DMA 状态枚举
 */
typedef enum {
    I2C_DMA_IDLE = 0,       /**< DMA 空闲 */
    I2C_DMA_BUSY,           /**< DMA 传输中 */
    I2C_DMA_ERROR           /**< DMA 传输错误 */
} I2C_DMA_State;

/**
 * @brief I2C 设备对象结构体
 * @note  该结构体包含了硬件句柄、DMA配置以及操作函数的指针
 */
typedef struct {
    /* --- 硬件配置部分 --- */
    I2C_TypeDef *i2c_periph;        /**< I2C 外设句柄 (如 I2C1) */
    uint32_t clk_speed;             /**< I2C 时钟速度 (Hz) */
    
    /* --- 协议配置部分 --- */
    I2C_CommMode comm_mode;         /**< 当前通信模式 (Mem/Non-Mem) */
    I2C_AddrMode addr_mode;         /**< 地址模式 (7bit/10bit) */
    
    /* --- DMA 配置部分 (仅硬件模式) --- */
    uint8_t use_dma;                /**< 是否启用 DMA (1:启用, 0:禁用) */
    DMA_TypeDef *dma_periph;        /**< DMA 控制器 (如 DMA1) */
    uint32_t dma_tx_channel;        /**< TX 通道号 (如 LL_DMA_CHANNEL_6) */
    uint32_t dma_rx_channel;        /**< RX 通道号 (如 LL_DMA_CHANNEL_7) */
    volatile I2C_DMA_State dma_tx_status; /**< TX 通道当前状态 */
    volatile I2C_DMA_State dma_rx_status; /**< RX 通道当前状态 */
    
    /* --- 软件 I2C 配置部分 --- */
    GPIO_TypeDef *scl_port;         /**< SCL GPIO 端口 */
    uint32_t scl_pin;               /**< SCL GPIO 引脚 */
    GPIO_TypeDef *sda_port;         /**< SDA GPIO 端口 */
    uint32_t sda_pin;               /**< SDA GPIO 引脚 */
    
    /* --- 操作接口 (多态实现) --- */
    
    /** @brief 初始化函数指针 */
    void (*init)(void *dev);
    
    /** @brief 阻塞写数据函数指针 */
    I2C_Result (*write)(void *dev, uint16_t dev_addr, uint16_t mem_addr, 
                        uint8_t *data, uint16_t size);
    
    /** @brief 阻塞读数据函数指针 */
    I2C_Result (*read)(void *dev, uint16_t dev_addr, uint16_t mem_addr, 
                       uint8_t *data, uint16_t size);
    
    /** @brief 设备存活检查函数指针 */
    I2C_Result (*check)(void *dev, uint16_t dev_addr);

    /** @brief DMA 非阻塞写数据函数指针 */
    I2C_Result (*write_dma)(void *dev, uint16_t dev_addr, uint16_t mem_addr, 
                            uint8_t *data, uint16_t size);

    /** @brief DMA 非阻塞读数据函数指针 */
    I2C_Result (*read_dma)(void *dev, uint16_t dev_addr, uint16_t mem_addr, 
                           uint8_t *data, uint16_t size);

} I2C_Device;

/* --- 宏定义工具 --- */

/**
 * @brief  GPIO 时钟使能宏
 * @param  port: GPIO 端口 (GPIOA, GPIOB...)
 */
#define ENABLE_GPIO_CLOCK(port) do { \
    if (port == GPIOA) LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_GPIOA); \
    else if (port == GPIOB) LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_GPIOB); \
    else if (port == GPIOC) LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_GPIOC); \
} while(0)

/**
 * @brief  I2C 外设时钟使能宏
 * @param  periph: I2C 外设 (I2C1, I2C2)
 */
#define ENABLE_I2C_CLOCK(periph) do { \
    if ((periph) == I2C1) LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_I2C1); \
    else if ((periph) == I2C2) LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_I2C2); \
} while(0)

/**
 * @brief  DMA 时钟使能宏
 * @param  dma: DMA 外设 (DMA1)
 */
#define ENABLE_DMA_CLOCK(dma) do { \
    if (dma == DMA1) LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_DMA1); \
} while(0)


/* --- 函数声明 --- */

#if ENABLE_HW_I2C
/* 硬件 I2C 相关 */
void HardwareI2C_Init(void *dev);
I2C_Result HardwareI2C_Write(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size);
I2C_Result HardwareI2C_Read(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size);
I2C_Result HardwareI2C_Check(void *dev, uint16_t dev_addr);
I2C_Result HardwareI2C_Write_DMA(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size);
I2C_Result HardwareI2C_Read_DMA(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size);

/* 中断处理 */
void I2C_DMA_TX_IRQHandler(I2C_Device *dev);
void I2C_DMA_RX_IRQHandler(I2C_Device *dev);

/* 构造函数 */
I2C_Device I2C_CreateHardwareDevice(I2C_TypeDef *i2c_periph, uint32_t clk_speed,
                                   I2C_CommMode comm_mode, I2C_AddrMode addr_mode,
                                   GPIO_TypeDef *scl_port, uint32_t scl_pin,
                                   GPIO_TypeDef *sda_port, uint32_t sda_pin,
                                   uint8_t use_dma, DMA_TypeDef *dma_periph,
                                   uint32_t dma_tx_channel, uint32_t dma_rx_channel);


/** @brief 全局 I2C1 设备句柄，用于中断路由 */
extern I2C_Device g_i2c1_dev;

#endif // 结束 ENABLE_HW_I2C

/* 软件 I2C 相关 */
#if ENABLE_SW_I2C
void SoftwareI2C_Init(void *dev);
I2C_Result SoftwareI2C_Write(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size);
I2C_Result SoftwareI2C_Read(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size);
I2C_Result SoftwareI2C_Check(void *dev, uint16_t dev_addr);



I2C_Device I2C_CreateSoftwareDevice(I2C_CommMode comm_mode, I2C_AddrMode addr_mode,
                                   GPIO_TypeDef *scl_port, uint32_t scl_pin,
                                   GPIO_TypeDef *sda_port, uint32_t sda_pin);

#endif // 结束 ENABLE_SW_I2C

#endif /* __I2C_INTERFACE_H__ */
