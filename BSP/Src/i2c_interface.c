/**
 * @file    i2c_interface.c
 * @brief   I2C 接口层实现
 * @details 包含硬件 I2C (Polling/DMA) 和 软件模拟 I2C 的具体实现。
 * 对 I2C 时序逻辑进行了封装，消除了读写函数间的代码冗余。
 * @author  西伯利亚小菜狗
 * @version 1.0
 * @date    2025-12-13
 */

#include "i2c_interface.h"
#include "delay.h"

#if ENABLE_HW_I2C
/** @brief 全局 I2C1 设备实例 (用于中断处理) */
I2C_Device g_i2c1_dev;

#define I2C_TIMEOUT_MAX 100000
/* ================================================================================== */
/* 私有辅助函数                                      */
/* ================================================================================== */

/**
 * @brief   内部函数：统一处理 I2C 主机请求 (Start -> Address -> MemAddr)
 * @details 处理 I2C 的起始序列，包括发送设备地址、处理内存模式下的寄存器地址发送、
 * 以及读模式下的 Repeat Start 处理。
 * @param   dev I2C 设备指针
 * @param   dev_addr 从机设备地址
 * @param   mem_addr 内存/寄存器地址
 * @param   dir 方向 (0: Write, 1: Read)
 * @return  I2C_Result 状态码
 */
static I2C_Result I2C_MasterRequest(I2C_Device *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t dir) {
    I2C_TypeDef *i2c = dev->i2c_periph;
    uint32_t timeout = I2C_TIMEOUT_MAX;

    /* 1. 等待总线空闲 */
    while(LL_I2C_IsActiveFlag_BUSY(i2c)) { 
        if(timeout-- == 0) return I2C_ERROR_BUSY; 
    }

    /* 2. Start */
    LL_I2C_GenerateStartCondition(i2c);
    timeout = I2C_TIMEOUT_MAX;
    while(!LL_I2C_IsActiveFlag_SB(i2c)) { 
        if(timeout-- == 0) return I2C_ERROR_TIMEOUT; 
    }

    /* 3. 发送从机地址 */
    uint8_t slave_addr = (dev->addr_mode == I2C_ADDR_7BIT) ? (uint8_t)((dev_addr << 1)) : (uint8_t)dev_addr;
    
    if (dev->comm_mode == I2C_MODE_MEM) {
        /* 写地址 */
        LL_I2C_TransmitData8(i2c, slave_addr | 0); 
        timeout = I2C_TIMEOUT_MAX;
        while(!LL_I2C_IsActiveFlag_ADDR(i2c)) { 
            if(timeout-- == 0) return I2C_ERROR_TIMEOUT; 
        }
        LL_I2C_ClearFlag_ADDR(i2c);

        /* 发送寄存器地址 */
        LL_I2C_TransmitData8(i2c, (uint8_t)(mem_addr & 0xFF));
        
        /* ============================================================ */
        /* 【核心修复】参照上传代码，必须等待 BTF (Byte Transfer Finished) */
        /* 对应标准库: I2C_EVENT_MASTER_BYTE_TRANSMITTED                */
        /* ============================================================ */
        timeout = I2C_TIMEOUT_MAX;
        while(!LL_I2C_IsActiveFlag_BTF(i2c)) {
             if(timeout-- == 0) return I2C_ERROR_TIMEOUT;
        }

        /* 读操作需要 Restart */
        if (dir == 1) {
            LL_I2C_GenerateStartCondition(i2c); 
            timeout = I2C_TIMEOUT_MAX;
            while(!LL_I2C_IsActiveFlag_SB(i2c)) { 
                if(timeout-- == 0) return I2C_ERROR_TIMEOUT; 
            }
            
            LL_I2C_TransmitData8(i2c, slave_addr | 1); // 读地址
            timeout = I2C_TIMEOUT_MAX;
            while(!LL_I2C_IsActiveFlag_ADDR(i2c)) { 
                if(timeout-- == 0) return I2C_ERROR_TIMEOUT; 
            }
            /* 注意：读模式下不要在这里清除 ADDR，要在 Read 函数里配合 STOP 清除 */
        }
    } 
    else {
        // OLED 等流模式逻辑不变...
        LL_I2C_TransmitData8(i2c, slave_addr | (dir ? 1 : 0));
        timeout = I2C_TIMEOUT_MAX;
        while(!LL_I2C_IsActiveFlag_ADDR(i2c)) { 
            if(timeout-- == 0) return I2C_ERROR_TIMEOUT; 
        }
        if (dir == 0) LL_I2C_ClearFlag_ADDR(i2c); 
    }

    return I2C_OK;
}

/**
 * @brief   内部函数：通用 DMA 配置
 * @param   dma DMA控制器
 * @param   channel DMA通道
 * @param   dir 传输方向
 * @param   buf 内存缓冲区地址
 * @param   len 数据长度
 * @param   periph_addr 外设寄存器地址
 */
static void I2C_DMA_Config(DMA_TypeDef *dma, uint32_t channel, uint32_t dir, uint8_t *buf, uint16_t len, uint32_t periph_addr) {
    LL_DMA_DisableChannel(dma, channel);
    LL_DMA_SetDataTransferDirection(dma, channel, dir);
    LL_DMA_SetMemoryAddress(dma, channel, (uint32_t)buf);
    LL_DMA_SetPeriphAddress(dma, channel, periph_addr);
    LL_DMA_SetDataLength(dma, channel, len);
    
    /* 基础配置确保不丢失 (防止外被修改) */
    LL_DMA_SetPeriphIncMode(dma, channel, LL_DMA_PERIPH_NOINCREMENT);
    LL_DMA_SetMemoryIncMode(dma, channel, LL_DMA_MEMORY_INCREMENT);
    LL_DMA_SetPeriphSize(dma, channel, LL_DMA_PDATAALIGN_BYTE);
    LL_DMA_SetMemorySize(dma, channel, LL_DMA_MDATAALIGN_BYTE);
    LL_DMA_SetMode(dma, channel, LL_DMA_MODE_NORMAL);
    
    /* 开启中断 */
    LL_DMA_EnableIT_TC(dma, channel);
    LL_DMA_EnableIT_TE(dma, channel);
    
    LL_DMA_EnableChannel(dma, channel);
}

/* ================================================================================== */
/* 硬件 I2C 实现                                     */
/* ================================================================================== */

/**
 * @brief  硬件 I2C 初始化
 * @param  dev 设备句柄
 */
void HardwareI2C_Init(void *dev) {
    I2C_Device *i2c_dev = (I2C_Device *)dev;
    
    ENABLE_GPIO_CLOCK(i2c_dev->scl_port);
    ENABLE_GPIO_CLOCK(i2c_dev->sda_port);
    ENABLE_I2C_CLOCK(i2c_dev->i2c_periph);
    
    LL_GPIO_InitTypeDef GPIO_InitStruct = {0};

    // 1. 先配置为普通推挽输出 (软件控制)
    GPIO_InitStruct.Pin = i2c_dev->scl_pin | i2c_dev->sda_pin;
    GPIO_InitStruct.Mode = LL_GPIO_MODE_OUTPUT;
    GPIO_InitStruct.Speed = LL_GPIO_SPEED_FREQ_HIGH;
    GPIO_InitStruct.OutputType = LL_GPIO_OUTPUT_OPENDRAIN;
    GPIO_InitStruct.Pull = LL_GPIO_PULL_UP;
    LL_GPIO_Init(i2c_dev->scl_port, &GPIO_InitStruct);
    
    // 2. 尝试手动产生 9 个时钟脉冲，解救死锁
    LL_GPIO_SetOutputPin(i2c_dev->sda_port, i2c_dev->sda_pin); // 尝试释放 SDA
    for(int i = 0; i < 9; i++) {
        LL_GPIO_ResetOutputPin(i2c_dev->scl_port, i2c_dev->scl_pin);
        Delay_us(I2C_SW_DELAY_US);
        LL_GPIO_SetOutputPin(i2c_dev->scl_port, i2c_dev->scl_pin);
        Delay_us(I2C_SW_DELAY_US);
    }
    
    // 3. 发送 STOP 信号
    LL_GPIO_ResetOutputPin(i2c_dev->sda_port, i2c_dev->sda_pin);
    LL_GPIO_SetOutputPin(i2c_dev->scl_port, i2c_dev->scl_pin);
    Delay_us(I2C_SW_DELAY_US);
    LL_GPIO_SetOutputPin(i2c_dev->sda_port, i2c_dev->sda_pin);
    /* ========================================================== */

    /* 2. 之后才是正常的硬件 I2C 引脚复用配置 (保持原代码不变) */
    ENABLE_I2C_CLOCK(i2c_dev->i2c_periph);

    GPIO_InitStruct.Pin = i2c_dev->scl_pin | i2c_dev->sda_pin;
    GPIO_InitStruct.Mode = LL_GPIO_MODE_ALTERNATE;
    GPIO_InitStruct.Speed = LL_GPIO_SPEED_FREQ_HIGH;
    GPIO_InitStruct.OutputType = LL_GPIO_OUTPUT_OPENDRAIN;
    GPIO_InitStruct.Pull = LL_GPIO_PULL_UP;
    LL_GPIO_Init(i2c_dev->scl_port, &GPIO_InitStruct);

    LL_I2C_Disable(i2c_dev->i2c_periph);
    LL_I2C_InitTypeDef I2C_InitStruct = {0};
    I2C_InitStruct.PeripheralMode = LL_I2C_MODE_I2C;
    I2C_InitStruct.ClockSpeed = i2c_dev->clk_speed;
    I2C_InitStruct.DutyCycle = LL_I2C_DUTYCYCLE_2;
    I2C_InitStruct.TypeAcknowledge = LL_I2C_ACK;
    I2C_InitStruct.OwnAddrSize = LL_I2C_OWNADDRESS1_7BIT;
    LL_I2C_Init(i2c_dev->i2c_periph, &I2C_InitStruct);
    
    if (i2c_dev->use_dma) {
        ENABLE_DMA_CLOCK(i2c_dev->dma_periph);
        /* 设置中断优先级 */
        NVIC_SetPriority(DMA1_Channel6_IRQn, NVIC_EncodePriority(NVIC_GetPriorityGrouping(), 5, 0));
        NVIC_EnableIRQ(DMA1_Channel6_IRQn);
        NVIC_SetPriority(DMA1_Channel7_IRQn, NVIC_EncodePriority(NVIC_GetPriorityGrouping(), 5, 0));
        NVIC_EnableIRQ(DMA1_Channel7_IRQn);
    }

    LL_I2C_Enable(i2c_dev->i2c_periph);
}

/**
 * @brief  硬件 I2C 阻塞写数据
 */
I2C_Result HardwareI2C_Write(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size) {
    I2C_Device *i2c_dev = (I2C_Device *)dev;
    uint32_t timeout;

    /* 1. 发送请求头 (Start -> Addr -> MemAddr) */
    I2C_Result res = I2C_MasterRequest(i2c_dev, dev_addr, mem_addr, 0);
    if (res != I2C_OK) return res;

    /* 2. 循环发送数据 */
    for (uint16_t i = 0; i < size; i++) {
        LL_I2C_TransmitData8(i2c_dev->i2c_periph, data[i]);
        
        // 【修正】增加超时保护，防止卡死
        timeout = 10000; 
        while(!LL_I2C_IsActiveFlag_TXE(i2c_dev->i2c_periph)) {
            // 如果检测到 NACK (应答失败)，立即退出
            if (LL_I2C_IsActiveFlag_AF(i2c_dev->i2c_periph)) {
                LL_I2C_ClearFlag_AF(i2c_dev->i2c_periph);
                LL_I2C_GenerateStopCondition(i2c_dev->i2c_periph);
                return I2C_ERROR_ACK;
            }
            if (timeout-- == 0) return I2C_ERROR_TIMEOUT;
        }
    }

    /* 3. 等待传输完成并停止 */
    timeout = 10000;
    while(!LL_I2C_IsActiveFlag_BTF(i2c_dev->i2c_periph)) {
         if (timeout-- == 0) {
             LL_I2C_GenerateStopCondition(i2c_dev->i2c_periph);
             return I2C_ERROR_TIMEOUT;
         }
    }
    LL_I2C_GenerateStopCondition(i2c_dev->i2c_periph);

    return I2C_OK;
}

/**
 * @brief  硬件 I2C 阻塞读数据
 */
I2C_Result HardwareI2C_Read(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size) {
    I2C_Device *i2c_dev = (I2C_Device *)dev;
    
    /* 发送请求头 (MasterRequest 内部已经处理了 ADDR 等待，但没有清除 ADDR) */
    if (I2C_MasterRequest(i2c_dev, dev_addr, mem_addr, 1) != I2C_OK) return I2C_ERROR_TIMEOUT;

    /* ============================================================ */
    /* 【核心修复】复刻标准库 MPU6050_ReadData 的读取逻辑             */
    /* ============================================================ */

    if (size == 1) {
        /* 1. 单字节读取特殊序列 */
        /* 对应: I2C_AcknowledgeConfig(I2C2, DISABLE); */
        LL_I2C_AcknowledgeNextData(i2c_dev->i2c_periph, LL_I2C_NACK); 
        
        /* 对应: I2C_GenerateSTOP(I2C2, ENABLE); 这里要特别注意顺序 */
        /* STM32F1 参考手册建议：Clear ADDR 后紧接着 STOP */
        LL_I2C_ClearFlag_ADDR(i2c_dev->i2c_periph);
        LL_I2C_GenerateStopCondition(i2c_dev->i2c_periph);
        
        /* 等待数据接收 (RXNE) */
        uint32_t timeout = I2C_TIMEOUT_MAX;
        while(!LL_I2C_IsActiveFlag_RXNE(i2c_dev->i2c_periph)) {
            if (timeout-- == 0) return I2C_ERROR_TIMEOUT;
        }
        /* 读取数据 */
        data[0] = LL_I2C_ReceiveData8(i2c_dev->i2c_periph);
    } 
    else if (size > 1) {
        /* 2. 多字节读取序列 */
        LL_I2C_AcknowledgeNextData(i2c_dev->i2c_periph, LL_I2C_ACK);
        LL_I2C_ClearFlag_ADDR(i2c_dev->i2c_periph);
        
        for (uint16_t i = 0; i < size; i++) {
            uint32_t timeout = I2C_TIMEOUT_MAX;
            
            /* 倒数第二个字节：准备 NACK 和 STOP */
            if (i == size - 1) {
                LL_I2C_AcknowledgeNextData(i2c_dev->i2c_periph, LL_I2C_NACK);
                LL_I2C_GenerateStopCondition(i2c_dev->i2c_periph);
            }

            while(!LL_I2C_IsActiveFlag_RXNE(i2c_dev->i2c_periph)) {
                if (timeout-- == 0) return I2C_ERROR_TIMEOUT;
            }
            data[i] = LL_I2C_ReceiveData8(i2c_dev->i2c_periph);
        }
    }
    
    /* 恢复默认 ACK，方便下次通信 */
    LL_I2C_AcknowledgeNextData(i2c_dev->i2c_periph, LL_I2C_ACK);
    
    return I2C_OK;
}

/**
 * @brief  硬件 I2C 设备在线检查
 */
I2C_Result HardwareI2C_Check(void *dev, uint16_t dev_addr) {
    I2C_Device *i2c_dev = (I2C_Device *)dev;
    uint32_t timeout = 10000;
    
    while(LL_I2C_IsActiveFlag_BUSY(i2c_dev->i2c_periph));
    
    LL_I2C_GenerateStartCondition(i2c_dev->i2c_periph);
    while(!LL_I2C_IsActiveFlag_SB(i2c_dev->i2c_periph));
    
    uint8_t slave_addr = (i2c_dev->addr_mode == I2C_ADDR_7BIT) ? (uint8_t)(dev_addr << 1) : (uint8_t)dev_addr;
    LL_I2C_TransmitData8(i2c_dev->i2c_periph, slave_addr);
    
    while(!LL_I2C_IsActiveFlag_ADDR(i2c_dev->i2c_periph)) {
        if (timeout-- == 0) {
            LL_I2C_GenerateStopCondition(i2c_dev->i2c_periph);
            return I2C_ERROR_ACK;
        }
    }
    
    LL_I2C_ClearFlag_ADDR(i2c_dev->i2c_periph);
    LL_I2C_GenerateStopCondition(i2c_dev->i2c_periph);
    return I2C_OK;
}

/**
 * @brief  硬件 I2C DMA 写数据
 */
I2C_Result HardwareI2C_Write_DMA(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size) {
    I2C_Device *i2c_dev = (I2C_Device *)dev;
    if (i2c_dev->dma_tx_status != I2C_DMA_IDLE) return I2C_ERROR_BUSY;

    /* 1. 发送请求头 (复用) */
    if (I2C_MasterRequest(i2c_dev, dev_addr, mem_addr, 0) != I2C_OK) return I2C_ERROR_TIMEOUT;

    /* 2. 设置状态并配置 DMA */
    i2c_dev->dma_tx_status = I2C_DMA_BUSY;
    I2C_DMA_Config(i2c_dev->dma_periph, i2c_dev->dma_tx_channel, 
                   LL_DMA_DIRECTION_MEMORY_TO_PERIPH, data, size, (uint32_t)&i2c_dev->i2c_periph->DR);

    /* 3. 使能 I2C DMA */
    LL_I2C_EnableDMAReq_TX(i2c_dev->i2c_periph);

    return I2C_OK;
}

/**
 * @brief  硬件 I2C DMA 读数据
 */
I2C_Result HardwareI2C_Read_DMA(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size) {
    I2C_Device *i2c_dev = (I2C_Device *)dev;
    if (i2c_dev->dma_rx_status != I2C_DMA_IDLE) return I2C_ERROR_BUSY;

    /* 1. 发送请求头 (复用) */
    /* 此时 ADDR 标志已置位，时钟拉低等待 */
    if (I2C_MasterRequest(i2c_dev, dev_addr, mem_addr, 1) != I2C_OK) return I2C_ERROR_TIMEOUT;

    /* 2. 准备读取逻辑 */
    LL_I2C_AcknowledgeNextData(i2c_dev->i2c_periph, LL_I2C_ACK);
    if (size == 1) LL_I2C_AcknowledgeNextData(i2c_dev->i2c_periph, LL_I2C_NACK);

    /* 3. 设置状态并配置 DMA */
    i2c_dev->dma_rx_status = I2C_DMA_BUSY;
    I2C_DMA_Config(i2c_dev->dma_periph, i2c_dev->dma_rx_channel, 
                   LL_DMA_DIRECTION_PERIPH_TO_MEMORY, data, size, (uint32_t)&i2c_dev->i2c_periph->DR);
    
    /* 4. 开启 DMA 并清除 ADDR (开始时钟) */
    LL_I2C_EnableDMAReq_RX(i2c_dev->i2c_periph);
    LL_I2C_ClearFlag_ADDR(i2c_dev->i2c_periph);

    return I2C_OK;
}

/* ================================================================================== */
/* 中断处理函数                                      */
/* ================================================================================== */

/**
 * @brief  I2C DMA TX 中断服务程序
 * @param  dev 触发中断的设备句柄
 */
void I2C_DMA_TX_IRQHandler(I2C_Device *dev) {
    if (LL_DMA_IsActiveFlag_TC6(dev->dma_periph)) { 
        LL_DMA_ClearFlag_TC6(dev->dma_periph);
        
        /* 1. 禁用 I2C DMA 请求 */
        LL_I2C_DisableDMAReq_TX(dev->i2c_periph);
        
        /* 2. 禁用 DMA 通道 */
        LL_DMA_DisableChannel(dev->dma_periph, dev->dma_tx_channel);
        
        /* 3. 等待 BTF (Byte Transfer Finished) */
        while(!LL_I2C_IsActiveFlag_BTF(dev->i2c_periph)); 
        
        /* 4. 生成 STOP */
        LL_I2C_GenerateStopCondition(dev->i2c_periph);
        
        dev->dma_tx_status = I2C_DMA_IDLE;
        
    } else if (LL_DMA_IsActiveFlag_TE6(dev->dma_periph)) {
        LL_DMA_ClearFlag_TE6(dev->dma_periph);
        LL_I2C_DisableDMAReq_TX(dev->i2c_periph);
        LL_DMA_DisableChannel(dev->dma_periph, dev->dma_tx_channel);
        LL_I2C_GenerateStopCondition(dev->i2c_periph);
        
        dev->dma_tx_status = I2C_DMA_ERROR;
    }
}

/**
 * @brief  I2C DMA RX 中断服务程序
 * @param  dev 触发中断的设备句柄
 */
void I2C_DMA_RX_IRQHandler(I2C_Device *dev) {
    if (LL_DMA_IsActiveFlag_TC7(dev->dma_periph)) {  
        LL_DMA_ClearFlag_TC7(dev->dma_periph);
        
        LL_I2C_DisableDMAReq_RX(dev->i2c_periph);
        LL_DMA_DisableChannel(dev->dma_periph, dev->dma_rx_channel);
        
        LL_I2C_GenerateStopCondition(dev->i2c_periph);
        LL_I2C_AcknowledgeNextData(dev->i2c_periph, LL_I2C_ACK); /* 恢复默认 ACK */
        
        dev->dma_rx_status = I2C_DMA_IDLE;
        
    } else if (LL_DMA_IsActiveFlag_TE7(dev->dma_periph)) {
        LL_DMA_ClearFlag_TE7(dev->dma_periph);
        LL_I2C_DisableDMAReq_RX(dev->i2c_periph);
        LL_DMA_DisableChannel(dev->dma_periph, dev->dma_rx_channel);
        LL_I2C_GenerateStopCondition(dev->i2c_periph);
        
        dev->dma_rx_status = I2C_DMA_ERROR;
    }
}

/* ================================================================================== */
/* 工厂创建函数                                      */
/* ================================================================================== */

/**
 * @brief  创建硬件 I2C 设备句柄
 * @param  i2c_periph I2C 外设 (I2C1)
 * @param  clk_speed  时钟速度 (如 400000)
 * @param  comm_mode  通信模式 (MEM/NON_MEM)
 * @param  addr_mode  地址模式 (7BIT)
 * @param  scl_port   SCL GPIO 端口
 * @param  scl_pin    SCL GPIO 引脚
 * @param  sda_port   SDA GPIO 端口
 * @param  sda_pin    SDA GPIO 引脚
 * @param  use_dma    是否启用 DMA
 * @param  dma_periph DMA 控制器 (DMA1)
 * @param  dma_tx_channel TX 通道 (LL_DMA_CHANNEL_6)
 * @param  dma_rx_channel RX 通道 (LL_DMA_CHANNEL_7)
 * @return I2C_Device 初始化后的设备结构体
 */
I2C_Device I2C_CreateHardwareDevice(I2C_TypeDef *i2c_periph, uint32_t clk_speed,
                                   I2C_CommMode comm_mode, I2C_AddrMode addr_mode,
                                   GPIO_TypeDef *scl_port, uint32_t scl_pin,
                                   GPIO_TypeDef *sda_port, uint32_t sda_pin,
                                   uint8_t use_dma, DMA_TypeDef *dma_periph,
                                   uint32_t dma_tx_channel, uint32_t dma_rx_channel) {
    I2C_Device dev;
    dev.i2c_periph = i2c_periph;
    dev.clk_speed = clk_speed;
    dev.comm_mode = comm_mode;
    dev.addr_mode = addr_mode;
    
    dev.use_dma = use_dma;
    dev.dma_periph = dma_periph;
    dev.dma_tx_channel = dma_tx_channel;
    dev.dma_rx_channel = dma_rx_channel;
    dev.dma_tx_status = I2C_DMA_IDLE;
    dev.dma_rx_status = I2C_DMA_IDLE;
    
    dev.scl_port = scl_port; dev.scl_pin = scl_pin;
    dev.sda_port = sda_port; dev.sda_pin = sda_pin;
    
    dev.init = HardwareI2C_Init;
    dev.write = HardwareI2C_Write;
    dev.read = HardwareI2C_Read;
    dev.check = HardwareI2C_Check;
    dev.write_dma = HardwareI2C_Write_DMA;
    dev.read_dma = HardwareI2C_Read_DMA;
    
    return dev;
}

#endif // 结束 ENABLE_HW_I2C

/* ================================================================================== */
/* 软件 I2C 实现                                     */
/* ================================================================================== */
#if ENABLE_SW_I2C
static void S_W_SCL(I2C_Device *dev, uint8_t val) {
    if(val) LL_GPIO_SetOutputPin(dev->scl_port, dev->scl_pin);
    else    LL_GPIO_ResetOutputPin(dev->scl_port, dev->scl_pin);
    Delay_us(I2C_SW_DELAY_US);
}
static void S_W_SDA(I2C_Device *dev, uint8_t val) {
    if(val) LL_GPIO_SetOutputPin(dev->sda_port, dev->sda_pin);
    else    LL_GPIO_ResetOutputPin(dev->sda_port, dev->sda_pin);
    Delay_us(I2C_SW_DELAY_US);
}
static uint8_t S_R_SDA(I2C_Device *dev) {
    return LL_GPIO_IsInputPinSet(dev->sda_port, dev->sda_pin);
}
static void S_I2C_Start(I2C_Device *dev) {
    S_W_SDA(dev, 1); S_W_SCL(dev, 1);
    S_W_SDA(dev, 0); S_W_SCL(dev, 0);
}
static void S_I2C_Stop(I2C_Device *dev) {
    S_W_SDA(dev, 0); S_W_SCL(dev, 1);
    S_W_SDA(dev, 1);
}
static void S_I2C_SendByte(I2C_Device *dev, uint8_t Byte) {
    for(uint8_t i = 0; i < 8; i++) {
        S_W_SDA(dev, Byte & (0x80 >> i));
        S_W_SCL(dev, 1); S_W_SCL(dev, 0);
    }
}
static uint8_t S_I2C_ReceiveByte(I2C_Device *dev) {
    uint8_t Byte = 0;
    S_W_SDA(dev, 1);
    for (uint8_t i = 0; i < 8; i++) {
        S_W_SCL(dev, 1);
        if (S_R_SDA(dev)) Byte |= (0x80 >> i);
        S_W_SCL(dev, 0);
    }
    return Byte;
}
static uint8_t S_I2C_ReceiveACK(I2C_Device *dev) {
    S_W_SDA(dev, 1); S_W_SCL(dev, 1);
    uint8_t ack = S_R_SDA(dev);
    S_W_SCL(dev, 0);
    return ack;
}
static void S_I2C_SendACK(I2C_Device *dev, uint8_t ack) {
    S_W_SDA(dev, ack);
    S_W_SCL(dev, 1); S_W_SCL(dev, 0);
}

void SoftwareI2C_Init(void *dev) {
    I2C_Device *d = (I2C_Device *)dev;
    ENABLE_GPIO_CLOCK(d->scl_port);
    ENABLE_GPIO_CLOCK(d->sda_port);
    
    LL_GPIO_InitTypeDef GPIO_InitStruct = {0};
    GPIO_InitStruct.Mode = LL_GPIO_MODE_OUTPUT;
    GPIO_InitStruct.Speed = LL_GPIO_SPEED_FREQ_HIGH;
    GPIO_InitStruct.OutputType = LL_GPIO_OUTPUT_OPENDRAIN;
    GPIO_InitStruct.Pull = LL_GPIO_PULL_UP;   /* 内部弱上拉，兼容无外部上拉的 OLED 模块 */

    GPIO_InitStruct.Pin = d->scl_pin;
    LL_GPIO_Init(d->scl_port, &GPIO_InitStruct);
    GPIO_InitStruct.Pin = d->sda_pin;
    LL_GPIO_Init(d->sda_port, &GPIO_InitStruct);
    
    LL_GPIO_SetOutputPin(d->scl_port, d->scl_pin);
    LL_GPIO_SetOutputPin(d->sda_port, d->sda_pin);
}

I2C_Result SoftwareI2C_Write(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size) {
    I2C_Device *d = (I2C_Device *)dev;
    uint8_t slave_addr = (d->addr_mode == I2C_ADDR_7BIT) ? (dev_addr << 1) : dev_addr;
    
    S_I2C_Start(d);
    S_I2C_SendByte(d, slave_addr);
    if(S_I2C_ReceiveACK(d)) { S_I2C_Stop(d); return I2C_ERROR_ACK; }
    
    if(d->comm_mode == I2C_MODE_MEM) {
        if(d->addr_mode == I2C_ADDR_7BIT && mem_addr > 0xFF) {
            S_I2C_SendByte(d, mem_addr >> 8);
            if(S_I2C_ReceiveACK(d)) { S_I2C_Stop(d); return I2C_ERROR_ACK; }
        }
        S_I2C_SendByte(d, mem_addr & 0xFF);
        if(S_I2C_ReceiveACK(d)) { S_I2C_Stop(d); return I2C_ERROR_ACK; }
    }
    
    for(uint16_t i=0; i<size; i++) {
        S_I2C_SendByte(d, data[i]);
        if(S_I2C_ReceiveACK(d)) { S_I2C_Stop(d); return I2C_ERROR_ACK; }
    }
    S_I2C_Stop(d);
    return I2C_OK;
}

I2C_Result SoftwareI2C_Read(void *dev, uint16_t dev_addr, uint16_t mem_addr, uint8_t *data, uint16_t size) {
    I2C_Device *d = (I2C_Device *)dev;
    uint8_t slave_addr = (d->addr_mode == I2C_ADDR_7BIT) ? (dev_addr << 1) : dev_addr;
    
    if(d->comm_mode == I2C_MODE_MEM) {
        S_I2C_Start(d);
        S_I2C_SendByte(d, slave_addr);
        if(S_I2C_ReceiveACK(d)) { S_I2C_Stop(d); return I2C_ERROR_ACK; }
        
        if(d->addr_mode == I2C_ADDR_7BIT && mem_addr > 0xFF) {
            S_I2C_SendByte(d, mem_addr >> 8);
            if(S_I2C_ReceiveACK(d)) { S_I2C_Stop(d); return I2C_ERROR_ACK; }
        }
        S_I2C_SendByte(d, mem_addr & 0xFF);
        if(S_I2C_ReceiveACK(d)) { S_I2C_Stop(d); return I2C_ERROR_ACK; }
    }
    
    S_I2C_Start(d);
    S_I2C_SendByte(d, slave_addr | 1);
    if(S_I2C_ReceiveACK(d)) { S_I2C_Stop(d); return I2C_ERROR_ACK; }
    
    for(uint16_t i=0; i<size; i++) {
        data[i] = S_I2C_ReceiveByte(d);
        S_I2C_SendACK(d, (i == size-1) ? 1 : 0);
    }
    S_I2C_Stop(d);
    return I2C_OK;
}

I2C_Result SoftwareI2C_Check(void *dev, uint16_t dev_addr) {
    I2C_Device *d = (I2C_Device *)dev;
    uint8_t slave_addr = (d->addr_mode == I2C_ADDR_7BIT) ? (dev_addr << 1) : dev_addr;
    S_I2C_Start(d);
    S_I2C_SendByte(d, slave_addr);
    uint8_t ack = S_I2C_ReceiveACK(d);
    S_I2C_Stop(d);
    return (ack == 0) ? I2C_OK : I2C_ERROR_ACK;
}

/**
 * @brief  创建软件 I2C 设备句柄
 */
I2C_Device I2C_CreateSoftwareDevice(I2C_CommMode comm_mode, I2C_AddrMode addr_mode,
                                   GPIO_TypeDef *scl_port, uint32_t scl_pin,
                                   GPIO_TypeDef *sda_port, uint32_t sda_pin) {
    I2C_Device dev;
    dev.i2c_periph = NULL;
    dev.clk_speed = 0;
    dev.comm_mode = comm_mode;
    dev.addr_mode = addr_mode;

    /* 软件 IIC 不支持 DMA，显式清零设备状态，避免使用未初始化字段 */
    dev.use_dma = 0;
    dev.dma_periph = NULL;
    dev.dma_tx_channel = 0;
    dev.dma_rx_channel = 0;
    dev.dma_tx_status = I2C_DMA_IDLE;
    dev.dma_rx_status = I2C_DMA_IDLE;

    dev.scl_port = scl_port; dev.scl_pin = scl_pin;
    dev.sda_port = sda_port; dev.sda_pin = sda_pin;
    
    dev.init = SoftwareI2C_Init;
    dev.write = SoftwareI2C_Write;
    dev.read = SoftwareI2C_Read;
    dev.check = SoftwareI2C_Check;
    dev.write_dma = NULL;
    dev.read_dma = NULL;
    
    return dev;
}

#endif // 结束 ENABLE_SW_I2C
