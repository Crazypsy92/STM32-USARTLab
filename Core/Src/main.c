/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "dma.h"
#include "usart.h"
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "bsp_includes.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */

/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */
/* 时钟就绪等待的有限自旋上限：按 HSI 8 MHz 起步估算约 100~200 ms，
 * 远大于 8 MHz 晶振起振（典型 1~2 ms）与 PLL 锁定时间。
 * 任何一步超时都降级到 HSI 8 MHz 并置 g_sys_clock_degraded，绝不无限死等。 */
#define CLOCK_READY_SPIN_MAX (200000U)

/** @brief 等待 RCC 就绪位，超时返回 0（有限次自旋，绝不空转死等）。 */
static uint8_t clock_wait_bits(volatile uint32_t *reg, uint32_t mask)
{
    uint32_t spin = CLOCK_READY_SPIN_MAX;

    while (((*reg & mask) == 0U) && (spin-- != 0U))
    {
    }
    return ((*reg & mask) != 0U) ? 1U : 0U;
}

/** @brief HSE/PLL 启动超时的安全降级：切回 HSI 8 MHz 并置降级标志。 */
static void clock_fallback_hsi(void)
{
    g_sys_clock_degraded = 1U;

    LL_RCC_PLL_Disable();
    LL_RCC_HSI_Enable();
    (void)clock_wait_bits(&RCC->CR, RCC_CR_HSIRDY);

    LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_HSI);
    {
        uint32_t spin = CLOCK_READY_SPIN_MAX;
        while (((RCC->CFGR & RCC_CFGR_SWS) != RCC_CFGR_SWS_HSI) &&
               (spin-- != 0U))
        {
        }
    }

    LL_RCC_SetAHBPrescaler(LL_RCC_SYSCLK_DIV_1);
    LL_RCC_SetAPB1Prescaler(LL_RCC_APB1_DIV_1);
    LL_RCC_SetAPB2Prescaler(LL_RCC_APB2_DIV_1);
    LL_Init1msTick(8000000);
    LL_SetSystemCoreClock(8000000);
}
/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_AFIO);
  LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_PWR);

  /* System interrupt init*/
  NVIC_SetPriorityGrouping(NVIC_PRIORITYGROUP_4);

  /* SysTick_IRQn interrupt configuration */
  NVIC_SetPriority(SysTick_IRQn, NVIC_EncodePriority(NVIC_GetPriorityGrouping(),15, 0));

  /* CubeMX 默认的 DisableRemap_SWJ 会同时关闭 JTAG-DP 与 SW-DP，
     程序一旦运行 SWD 调试/下载口即断开。PB10/PB11 不属于 SWJ 引脚，
     改为 NOJTAG 保留 SW-DP，二者无冲突。 */
  /** NOJTAG: JTAG-DP Disabled and SW-DP Enabled
  */
  LL_GPIO_AF_Remap_SWJ_NOJTAG();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_DMA_Init();
  MX_USART1_UART_Init();
  /* USER CODE BEGIN 2 */

  /* 1. 尽早启动 USART1 环形队列驱动，避免初始化 OLED 期间漏收数据：
        DMA1_Channel5 循环接收 + 1024 B RX 环 + 512 B TX 环，115200 8N1 */
  MyUart_Init();

  /* 2. 统一时间基准：SysTick 1ms 心跳 + DWT 微秒计时 */
  Timebase_Init();

  /* 3. 按键（裸机 MultiButton），驱动内部完成 GPIO 初始化 */
  KEY_Init();

  /* 4. OLED 初始化：总线与引脚配置在 oled_port.c 中完成 */
  Delay_ms(100);            /* 上电稳定后再发 OLED 初始化命令 */
  OLED_Init(&g_oled);
  OLED_Clear(&g_oled);

  /* 5. 防挂死底线：先记录 RCC->CSR 复位原因，再启动 IWDG（约 1.28 s） */
  SysGuard_Init();

  /* 6. 环形队列演示应用：上电自检 + 回显 */
  App_USART_Test_Init();

  /* 6.0 串口指令解析器：行缓冲清零（默认 Echo=OFF，指令模式可用） */
  UartCmd_Init();

  /* 6.1 VOFA+ FireWater 周期输出：默认开启，可在菜单 Ring Monitor 中关闭 */
  VofaPlot_Init();

  /* 7. EC11 菜单：编码器、按键、OLED 菜单系统初始化 */
  AppMenuTest_Init();

  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
    SysGuard_Task();        /* 卡死注入触发（正常路径仅一个字节判断） */
    uart_strategy_task();   /* 处理菜单/SWD 策略切换、Flush/Clear 请求并刷新快照 */
    App_USART_Test_Task();  /* 环形队列任务：DMA 增量搬运 + 非阻塞回显 */
    UartCmd_Task();         /* 串口指令解析：Echo=OFF 时消费 RX 并执行控制指令 */
    VofaPlot_Task();        /* VOFA+ FireWater 周期发送（10 Hz，整行入队） */
    AppMenuTest_Task();     /* 菜单任务：事件分发、菜单绘制、OLED 刷新 */
    SysGuard_Feed();        /* 主循环正常路径喂狗 */
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  uint32_t spin;

  LL_FLASH_SetLatency(LL_FLASH_LATENCY_2);
  spin = CLOCK_READY_SPIN_MAX;
  while((LL_FLASH_GetLatency()!= LL_FLASH_LATENCY_2) && (spin-- != 0U))
  {
  }
  if (LL_FLASH_GetLatency() != LL_FLASH_LATENCY_2)
  {
    /* Flash 等待周期未生效时继续跑 PLL 有取指风险：直接降级到 HSI。 */
    clock_fallback_hsi();
    return;
  }

  LL_RCC_HSE_Enable();

   /* Wait till HSE is ready（有限超时，超时降级 HSI） */
  if (clock_wait_bits(&RCC->CR, RCC_CR_HSERDY) == 0U)
  {
    clock_fallback_hsi();
    return;
  }

  LL_RCC_PLL_ConfigDomain_SYS(LL_RCC_PLLSOURCE_HSE_DIV_1, LL_RCC_PLL_MUL_9);
  LL_RCC_PLL_Enable();

   /* Wait till PLL is ready（有限超时，超时降级 HSI） */
  if (clock_wait_bits(&RCC->CR, RCC_CR_PLLRDY) == 0U)
  {
    clock_fallback_hsi();
    return;
  }

  LL_RCC_SetAHBPrescaler(LL_RCC_SYSCLK_DIV_1);
  LL_RCC_SetAPB1Prescaler(LL_RCC_APB1_DIV_2);
  LL_RCC_SetAPB2Prescaler(LL_RCC_APB2_DIV_1);
  LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_PLL);

   /* Wait till System clock is ready（有限超时，超时降级 HSI） */
  if (clock_wait_bits(&RCC->CFGR, RCC_CFGR_SWS_PLL) == 0U)
  {
    clock_fallback_hsi();
    return;
  }

  LL_Init1msTick(72000000);
  LL_SetSystemCoreClock(72000000);
}

/* USER CODE BEGIN 4 */

/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* 明确的安全错误态：关闭中断 + PC13 低频闪烁（低电平点亮）。
     IWDG 若已启动，这里不喂狗，约 1.28 s 后自动复位尝试恢复；
     不再使用无提示的无限静默空循环。 */
  __disable_irq();
  for (;;)
  {
    volatile uint32_t spin = 400000U;

    LL_GPIO_TogglePin(GPIOC, LL_GPIO_PIN_13);
    while (spin-- != 0U)
    {
      __NOP();
    }
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
