#include <stdbool.h>
#include <stdint.h>

#include "soc.h"

#include "ADC/ADC.h"

#ifdef STM32L1

#include "ADC_STM32.h"

ADC_HandleTypeDef g_adc[hwADC_Instance_MAX];

/* Driver state is private; the public W-Link API is unchanged.
 * Initialization/deinitialization remains serialized by the upper layer.
 * Keep a failed-but-clocked ADC's bus clock until explicit deinit/reset. */
static volatile bool s_adc_ready[hwADC_Instance_MAX];
static bool s_adc_clocked[hwADC_Instance_MAX];

static unsigned ADC_ClockGroup(hwADC_Instance inst)
{
    switch (inst)
    {
#if defined(ADC1_BASE)
        case hwADC_Instance_1: return 1U;
#endif
        default: return 0;
    }
}

static ADC_TypeDef * ADC_GetInstance(hwADC_Instance inst)
{
    switch (inst)
    {
#if defined(ADC1_BASE)
        case hwADC_Instance_1: return ADC1;
#endif
        default: return 0;
    }
}

static void WLink_ADC_EnableBusClock(unsigned group)
{
    switch (group)
    {
#if defined(ADC1_BASE)
        case 1U: __HAL_RCC_ADC1_CLK_ENABLE(); break;
#endif
        default: break;
    }
}

static void WLink_ADC_DisableBusClock(unsigned group)
{
    switch (group)
    {
#if defined(ADC1_BASE)
        case 1U: __HAL_RCC_ADC1_CLK_DISABLE(); break;
#endif
        default: break;
    }
}

/* L1 conversion clock is the dedicated HSI16 oscillator.
 * Enabling the APB2 peripheral gate alone is not sufficient. */
static bool ADC_ClockIsValid(hwADC_Instance inst)
{
    return (RCC->CR & RCC_CR_HSIRDY) != 0U &&
           g_adc[inst].Init.ClockPrescaler == ADC_CLOCK_ASYNC_DIV4;
}

static HAL_StatusTypeDef ADC_PrepareKernelClock(hwADC_Instance inst)
{
    __HAL_RCC_HSI_ENABLE();
    uint32_t remaining = 1000000U;
    while ((RCC->CR & RCC_CR_HSIRDY) == 0U && remaining != 0U)
        --remaining;

    /* 16 MHz / 4 is conservative for low-rate measurements.
     * Keep HSI enabled: other peripherals may also consume it. */
    g_adc[inst].Init.ClockPrescaler = ADC_CLOCK_ASYNC_DIV4;
    return ADC_ClockIsValid(inst) ? HAL_OK : HAL_TIMEOUT;
}

static uint32_t ADC_Channel_To_HAL(hwADC_Channel_Index ch)
{
    switch (ch) {
#if defined(ADC_CHANNEL_0)
        case hwADC_Channel_Index_0:  return ADC_CHANNEL_0;
#endif
#if defined(ADC_CHANNEL_1)
        case hwADC_Channel_Index_1:  return ADC_CHANNEL_1;
#endif
#if defined(ADC_CHANNEL_2)
        case hwADC_Channel_Index_2:  return ADC_CHANNEL_2;
#endif
#if defined(ADC_CHANNEL_3)
        case hwADC_Channel_Index_3:  return ADC_CHANNEL_3;
#endif
#if defined(ADC_CHANNEL_4)
        case hwADC_Channel_Index_4:  return ADC_CHANNEL_4;
#endif
#if defined(ADC_CHANNEL_5)
        case hwADC_Channel_Index_5:  return ADC_CHANNEL_5;
#endif
#if defined(ADC_CHANNEL_6)
        case hwADC_Channel_Index_6:  return ADC_CHANNEL_6;
#endif
#if defined(ADC_CHANNEL_7)
        case hwADC_Channel_Index_7:  return ADC_CHANNEL_7;
#endif
#if defined(ADC_CHANNEL_8)
        case hwADC_Channel_Index_8:  return ADC_CHANNEL_8;
#endif
#if defined(ADC_CHANNEL_9)
        case hwADC_Channel_Index_9:  return ADC_CHANNEL_9;
#endif
#if defined(ADC_CHANNEL_10)
        case hwADC_Channel_Index_10: return ADC_CHANNEL_10;
#endif
#if defined(ADC_CHANNEL_11)
        case hwADC_Channel_Index_11: return ADC_CHANNEL_11;
#endif
#if defined(ADC_CHANNEL_12)
        case hwADC_Channel_Index_12: return ADC_CHANNEL_12;
#endif
#if defined(ADC_CHANNEL_13)
        case hwADC_Channel_Index_13: return ADC_CHANNEL_13;
#endif
#if defined(ADC_CHANNEL_14)
        case hwADC_Channel_Index_14: return ADC_CHANNEL_14;
#endif
#if defined(ADC_CHANNEL_15)
        case hwADC_Channel_Index_15: return ADC_CHANNEL_15;
#endif
#if defined(ADC_CHANNEL_16)
        case hwADC_Channel_Index_16: return ADC_CHANNEL_16;
#endif
#if defined(ADC_CHANNEL_17)
        case hwADC_Channel_Index_17: return ADC_CHANNEL_17;
#endif
#if defined(ADC_CHANNEL_18)
        case hwADC_Channel_Index_18: return ADC_CHANNEL_18;
#endif
#if defined(ADC_CHANNEL_19)
        case hwADC_Channel_Index_19: return ADC_CHANNEL_19;
#endif
#if defined(ADC_CHANNEL_20)
        case hwADC_Channel_Index_20: return ADC_CHANNEL_20;
#endif
#if defined(ADC_CHANNEL_21)
        case hwADC_Channel_Index_21: return ADC_CHANNEL_21;
#endif
#if defined(ADC_CHANNEL_22)
        case hwADC_Channel_Index_22: return ADC_CHANNEL_22;
#endif
#if defined(ADC_CHANNEL_23)
        case hwADC_Channel_Index_23: return ADC_CHANNEL_23;
#endif
#if defined(ADC_CHANNEL_24)
        case hwADC_Channel_Index_24: return ADC_CHANNEL_24;
#endif
#if defined(ADC_CHANNEL_25)
        case hwADC_Channel_Index_25: return ADC_CHANNEL_25;
#endif
#if defined(ADC_CHANNEL_26)
        case hwADC_Channel_Index_26: return ADC_CHANNEL_26;
#endif
#if defined(STM32L151xCA) || defined (STM32L151xD) || defined (STM32L152xCA) || defined (STM32L152xD) || defined (STM32L162xCA) || defined (STM32L162xD) || defined(STM32L151xE) || defined(STM32L151xDX) || defined (STM32L152xE) || defined (STM32L152xDX) || defined (STM32L162xE) || defined (STM32L162xDX)
#if defined(ADC_CHANNEL_27)
        case hwADC_Channel_Index_27: return ADC_CHANNEL_27;
#endif
#if defined(ADC_CHANNEL_28)
        case hwADC_Channel_Index_28: return ADC_CHANNEL_28;
#endif
#if defined(ADC_CHANNEL_29)
        case hwADC_Channel_Index_29: return ADC_CHANNEL_29;
#endif
#if defined(ADC_CHANNEL_30)
        case hwADC_Channel_Index_30: return ADC_CHANNEL_30;
#endif
#if defined(ADC_CHANNEL_31)
        case hwADC_Channel_Index_31: return ADC_CHANNEL_31;
#endif
#endif
        default: return UINT32_MAX;
    }
}

hwADC_OpResult ADC_Instance_Init(hwADC_Instance inst)
{
    if ((unsigned)inst >= (unsigned)hwADC_Instance_MAX)
        return hwADC_InvalidParameter;

    ADC_TypeDef *instance = ADC_GetInstance(inst);
    if (instance == 0)
        return hwADC_InvalidParameter;
    if (s_adc_ready[inst])
        return hwADC_OK;
    /* A previous HAL failure may leave ADCAL/ADEN asserted. Do not
     * start a second initialization over it; explicitly deinit/reset first. */
    if (s_adc_clocked[inst])
        return hwADC_HwError;

    g_adc[inst] = (ADC_HandleTypeDef){0};
    g_adc[inst].Instance = instance;

    HAL_StatusTypeDef status = ADC_PrepareKernelClock(inst);
    if (status != HAL_OK)
    {
        g_adc[inst].Instance = 0;
        return hwADC_HwError;
    }

    WLink_ADC_EnableBusClock(ADC_ClockGroup(inst));
    s_adc_clocked[inst] = true;

    g_adc[inst].Init.Resolution            = ADC_RESOLUTION_12B;
    g_adc[inst].Init.DataAlign             = ADC_DATAALIGN_RIGHT;
    g_adc[inst].Init.ScanConvMode          = ADC_SCAN_DISABLE;
    g_adc[inst].Init.EOCSelection          = ADC_EOC_SINGLE_CONV;
    g_adc[inst].Init.LowPowerAutoWait      = DISABLE;
    g_adc[inst].Init.LowPowerAutoPowerOff  = DISABLE;
    g_adc[inst].Init.ChannelsBank          = ADC_CHANNELS_BANK_A;
    g_adc[inst].Init.ContinuousConvMode    = DISABLE;
    g_adc[inst].Init.NbrOfConversion       = 1;
    g_adc[inst].Init.DiscontinuousConvMode = DISABLE;
    g_adc[inst].Init.ExternalTrigConv      = ADC_SOFTWARE_START;
    g_adc[inst].Init.ExternalTrigConvEdge  = ADC_EXTERNALTRIGCONVEDGE_NONE;
    g_adc[inst].Init.DMAContinuousRequests = DISABLE;

    status = HAL_ADC_Init(&g_adc[inst]);
    if (status != HAL_OK)
        return hwADC_HwError;

    /* The BSP/HAL MSP hook can change the clock tree during HAL_ADC_Init. */
    if (!ADC_ClockIsValid(inst))
    {
        return hwADC_HwError;
    }

    s_adc_ready[inst] = true;
    return hwADC_OK;
}

hwADC_OpResult ADC_Instance_DeInit(hwADC_Instance inst)
{
    if ((unsigned)inst >= (unsigned)hwADC_Instance_MAX ||
        ADC_GetInstance(inst) == 0)
        return hwADC_InvalidParameter;

    if (!s_adc_clocked[inst])
        return hwADC_OK;

    /* Disable this IRQ dispatch before the peripheral is deinitialized. */
    s_adc_ready[inst] = false;
    HAL_StatusTypeDef status = HAL_ADC_DeInit(&g_adc[inst]);
    if (status != HAL_OK)
        return hwADC_HwError;

    unsigned group = ADC_ClockGroup(inst);
    s_adc_clocked[inst] = false;
    g_adc[inst].Instance = 0;

    /* Do not gate a shared ADC12/ADC34/ADC345 clock with a live peer. */
    for (unsigned i = 0U; i < (unsigned)hwADC_Instance_MAX; ++i)
        if (s_adc_clocked[i] && ADC_ClockGroup((hwADC_Instance)i) == group)
            return hwADC_OK;

    WLink_ADC_DisableBusClock(group);
    return hwADC_OK;
}

hwADC_OpResult ADC_ConfigChannel(hwADC_Instance inst, hwADC_Channel_Index ch)
{
    if ((unsigned)inst >= (unsigned)hwADC_Instance_MAX ||
        (unsigned)ch >= (unsigned)hwADC_Channel_Index_MAX ||
        ADC_GetInstance(inst) == 0)
        return hwADC_InvalidParameter;
    if (!s_adc_ready[inst])
        return hwADC_HwError;

    ADC_ChannelConfTypeDef cfg = {0};
    cfg.Channel = ADC_Channel_To_HAL(ch);
    if (cfg.Channel == UINT32_MAX)
        return hwADC_InvalidParameter;


    cfg.Rank         = ADC_REGULAR_RANK_1;
    cfg.SamplingTime = ADC_SAMPLETIME_384CYCLES;

    if (HAL_ADC_ConfigChannel(&g_adc[inst], &cfg) != HAL_OK)
        return hwADC_HwError;

    return hwADC_OK;
}

#define WLINK_ADC_IRQ_HANDLER ADC1_IRQHandler
#define WLINK_ADC_IRQ_NUMBER ADC1_IRQn

#if defined(WLINK_ADC_IRQ_HANDLER) && (defined(ADC1_BASE))
void WLINK_ADC_IRQ_HANDLER(void)
{
#if defined(ADC1_BASE)
    if (s_adc_ready[hwADC_Instance_1])
        HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_1]);
#endif
}
#endif

void ADC_NVIC_Init(void)
{
#if defined(WLINK_ADC_IRQ_HANDLER) && (defined(ADC1_BASE))
    HAL_NVIC_SetPriority(WLINK_ADC_IRQ_NUMBER, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
}

void ADC_NVIC_DeInit(void)
{
#if defined(WLINK_ADC_IRQ_HANDLER) && (defined(ADC1_BASE))
    HAL_NVIC_DisableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
}

#endif // STM32L1
