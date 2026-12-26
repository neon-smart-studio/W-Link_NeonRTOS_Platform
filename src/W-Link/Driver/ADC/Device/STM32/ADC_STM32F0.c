#include <stdbool.h>
#include <stdint.h>

#include "soc.h"

#include "ADC/ADC.h"

#ifdef STM32F0

#include "ADC_STM32.h"

ADC_HandleTypeDef g_adc[hwADC_Instance_MAX];

/* Driver state is private; the public W-Link API is unchanged.
 * Initialization/deinitialization remains serialized by the upper layer.
 * Keep a failed-but-clocked ADC's bus clock until explicit deinit/reset. */
static volatile bool s_adc_ready[hwADC_Instance_MAX];
static bool s_adc_clocked[hwADC_Instance_MAX];
static uint32_t s_adc_selected_channel = UINT32_MAX;

static unsigned ADC_ClockGroup(hwADC_Instance inst)
{
    switch (inst)
    {
#if defined(ADC1_BASE)
        case hwADC_Instance_1: return 1U;
#endif
        default: return 0U;
    }
}

static ADC_TypeDef *ADC_GetInstance(hwADC_Instance inst)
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
        case 1U:
            __HAL_RCC_ADC1_CLK_ENABLE();
            break;
#endif
        default: break;
    }
}

static void WLink_ADC_DisableBusClock(unsigned group)
{
    switch (group)
    {
#if defined(ADC1_BASE)
        case 1U:
            __HAL_RCC_ADC1_CLK_DISABLE();
            break;
#endif
        default: break;
    }
}

/* Preserve F0's original HSI14 asynchronous mode when possible.
 * Explicitly start its oscillator; bounded wait does not require an RTOS tick.
 * If it does not start, fall back to the synchronous divided clock. */
static HAL_StatusTypeDef ADC_PrepareKernelClock(hwADC_Instance inst)
{
    __HAL_RCC_HSI14_ENABLE();
    uint32_t remaining = 1000000U;
    while ((RCC->CR2 & RCC_CR2_HSI14RDY) == 0U && remaining != 0U)
        --remaining;
    if ((RCC->CR2 & RCC_CR2_HSI14RDY) != 0U)
    {
        g_adc[inst].Init.ClockPrescaler = ADC_CLOCK_ASYNC_DIV1;
        return HAL_OK;
    }
    const uint32_t hz = HAL_RCC_GetHCLKFreq();
    if (hz < 4U || hz > 56000000U)
        return HAL_TIMEOUT;
    g_adc[inst].Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4;
    return HAL_OK;
}

static uint32_t ADC_Channel_To_HAL(hwADC_Channel_Index ch)
{
    switch (ch)
    {
        case hwADC_Channel_Index_0:  return ADC_CHANNEL_0;
        case hwADC_Channel_Index_1:  return ADC_CHANNEL_1;
        case hwADC_Channel_Index_2:  return ADC_CHANNEL_2;
        case hwADC_Channel_Index_3:  return ADC_CHANNEL_3;
        case hwADC_Channel_Index_4:  return ADC_CHANNEL_4;
        case hwADC_Channel_Index_5:  return ADC_CHANNEL_5;
        case hwADC_Channel_Index_6:  return ADC_CHANNEL_6;
        case hwADC_Channel_Index_7:  return ADC_CHANNEL_7;
        case hwADC_Channel_Index_8:  return ADC_CHANNEL_8;
        case hwADC_Channel_Index_9:  return ADC_CHANNEL_9;
        case hwADC_Channel_Index_10: return ADC_CHANNEL_10;
        case hwADC_Channel_Index_11: return ADC_CHANNEL_11;
        case hwADC_Channel_Index_12: return ADC_CHANNEL_12;
        case hwADC_Channel_Index_13: return ADC_CHANNEL_13;
        case hwADC_Channel_Index_14: return ADC_CHANNEL_14;
        case hwADC_Channel_Index_15: return ADC_CHANNEL_15;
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
    s_adc_selected_channel = UINT32_MAX;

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
    g_adc[inst].Init.ScanConvMode          = ADC_SCAN_DIRECTION_FORWARD;
    g_adc[inst].Init.EOCSelection          = ADC_EOC_SINGLE_CONV;
    g_adc[inst].Init.LowPowerAutoWait      = DISABLE;
    g_adc[inst].Init.LowPowerAutoPowerOff  = DISABLE;
    g_adc[inst].Init.ContinuousConvMode    = DISABLE;
    g_adc[inst].Init.DiscontinuousConvMode = DISABLE;
    g_adc[inst].Init.ExternalTrigConv      = ADC_SOFTWARE_START;
    g_adc[inst].Init.ExternalTrigConvEdge  = ADC_EXTERNALTRIGCONVEDGE_NONE;
    g_adc[inst].Init.DMAContinuousRequests = DISABLE;
    g_adc[inst].Init.Overrun               = ADC_OVR_DATA_OVERWRITTEN;
    g_adc[inst].Init.SamplingTimeCommon    = ADC_SAMPLETIME_239CYCLES_5;


    status = HAL_ADC_Init(&g_adc[inst]);
    if (status != HAL_OK)
        return hwADC_HwError;

    if ((g_adc[inst].Init.ClockPrescaler == ADC_CLOCK_ASYNC_DIV1 &&
         (RCC->CR2 & RCC_CR2_HSI14RDY) == 0U) ||
        (g_adc[inst].Init.ClockPrescaler == ADC_CLOCK_SYNC_PCLK_DIV4 &&
         HAL_RCC_GetHCLKFreq() > 56000000U))
    {
        return hwADC_HwError;
    }

    status = HAL_ADCEx_Calibration_Start(&g_adc[inst]);
    if (status != HAL_OK)
        return hwADC_HwError;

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
    s_adc_selected_channel = UINT32_MAX;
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


    cfg.Rank = ADC_RANK_CHANNEL_NUMBER;

    /* Fixed sequencer: selecting another channel must replace the old rank,
     * otherwise successive per-channel reads can keep returning its value. */
    if (s_adc_selected_channel != UINT32_MAX &&
        s_adc_selected_channel != cfg.Channel)
    {
        ADC_ChannelConfTypeDef old = {0};
        old.Channel = s_adc_selected_channel;
        old.Rank = ADC_RANK_NONE;
        old.SamplingTime = ADC_SAMPLETIME_239CYCLES_5;
        if (HAL_ADC_ConfigChannel(&g_adc[inst], &old) != HAL_OK)
            return hwADC_HwError;
        s_adc_selected_channel = UINT32_MAX;
    }

    cfg.SamplingTime = ADC_SAMPLETIME_239CYCLES_5;

    if (HAL_ADC_ConfigChannel(&g_adc[inst], &cfg) != HAL_OK)
        return hwADC_HwError;
    s_adc_selected_channel = cfg.Channel;

    return hwADC_OK;
}

#if defined(STM32F051x8) || defined(STM32F058xx) || defined(STM32F071xB) || defined(STM32F072xB) || defined(STM32F078xx) || defined(STM32F091xC) || defined(STM32F098xx)
#define WLINK_ADC_IRQ_HANDLER ADC1_COMP_IRQHandler
#define WLINK_ADC_IRQ_NUMBER ADC1_COMP_IRQn
#else
#define WLINK_ADC_IRQ_HANDLER ADC1_IRQHandler
#define WLINK_ADC_IRQ_NUMBER ADC1_IRQn
#endif

#if defined(ADC1_BASE)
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
#if defined(ADC1_BASE)
    HAL_NVIC_SetPriority(WLINK_ADC_IRQ_NUMBER, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
}

void ADC_NVIC_DeInit(void)
{
#if defined(ADC1_BASE)
    HAL_NVIC_DisableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
}

#endif // STM32F0
