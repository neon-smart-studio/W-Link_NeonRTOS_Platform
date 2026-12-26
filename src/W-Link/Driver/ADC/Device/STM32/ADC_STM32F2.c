#include <stdbool.h>
#include <stdint.h>

#include "soc.h"

#include "ADC/ADC.h"

#ifdef STM32F2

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
#if defined(ADC2_BASE)
        case hwADC_Instance_2: return 2U;
#endif
#if defined(ADC3_BASE)
        case hwADC_Instance_3: return 3U;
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
#if defined(ADC2_BASE)
        case hwADC_Instance_2: return ADC2;
#endif
#if defined(ADC3_BASE)
        case hwADC_Instance_3: return ADC3;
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
#if defined(ADC2_BASE)
        case 2U:
            __HAL_RCC_ADC2_CLK_ENABLE();
            break;
#endif
#if defined(ADC3_BASE)
        case 3U:
            __HAL_RCC_ADC3_CLK_ENABLE();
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
#if defined(ADC2_BASE)
        case 2U:
            __HAL_RCC_ADC2_CLK_DISABLE();
            break;
#endif
#if defined(ADC3_BASE)
        case 3U:
            __HAL_RCC_ADC3_CLK_DISABLE();
            break;
#endif
        default: break;
    }
}

/* ADC common prescaler comes from APB2. A conservative 15 MHz default
 * suits slow W-Link metering. Override only with the target datasheet's
 * electrical conditions verified. These ADCs have no HAL self-calibration API. */
#ifndef WLINK_ADC_MAX_CLOCK_HZ
#define WLINK_ADC_MAX_CLOCK_HZ 15000000U
#endif

static HAL_StatusTypeDef ADC_PrepareKernelClock(hwADC_Instance inst)
{
    const uint32_t hz = HAL_RCC_GetPCLK2Freq();
    if (hz == 0U || WLINK_ADC_MAX_CLOCK_HZ == 0U)
        return HAL_ERROR;

    /* Common prescaler may not be changed while a peer ADC is initialized. */
    for (unsigned i = 0U; i < (unsigned)hwADC_Instance_MAX; ++i)
    {
        if (i != (unsigned)inst && s_adc_clocked[i])
        {
            if (!s_adc_ready[i])
                return HAL_ERROR;
            const uint32_t p = g_adc[i].Init.ClockPrescaler;
            uint32_t d;
            switch (p)
            {
                case ADC_CLOCK_SYNC_PCLK_DIV2: d = 2U; break;
                case ADC_CLOCK_SYNC_PCLK_DIV4: d = 4U; break;
                case ADC_CLOCK_SYNC_PCLK_DIV6: d = 6U; break;
                case ADC_CLOCK_SYNC_PCLK_DIV8: d = 8U; break;
                default: return HAL_ERROR;
            }
            if ((uint64_t)hz > (uint64_t)WLINK_ADC_MAX_CLOCK_HZ * d)
                return HAL_ERROR;
            g_adc[inst].Init.ClockPrescaler = p;
            return HAL_OK;
        }
    }
    /* Prefer /4 or slower, not the HAL zero-initialized /2 default. */
    if ((uint64_t)hz <= (uint64_t)WLINK_ADC_MAX_CLOCK_HZ * 4U)
        g_adc[inst].Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4;
    else if ((uint64_t)hz <= (uint64_t)WLINK_ADC_MAX_CLOCK_HZ * 6U)
        g_adc[inst].Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV6;
    else if ((uint64_t)hz <= (uint64_t)WLINK_ADC_MAX_CLOCK_HZ * 8U)
        g_adc[inst].Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV8;
    else
        return HAL_ERROR;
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

    HAL_StatusTypeDef status = ADC_PrepareKernelClock(inst);
    if (status != HAL_OK)
    {
        g_adc[inst].Instance = 0;
        return hwADC_HwError;
    }

    WLink_ADC_EnableBusClock(ADC_ClockGroup(inst));
    s_adc_clocked[inst] = true;

    g_adc[inst].Init.Resolution            = ADC_RESOLUTION_12B;
    g_adc[inst].Init.ScanConvMode          = DISABLE;
    g_adc[inst].Init.ContinuousConvMode    = DISABLE;
    g_adc[inst].Init.DiscontinuousConvMode = DISABLE;
    g_adc[inst].Init.ExternalTrigConv      = ADC_SOFTWARE_START;
    g_adc[inst].Init.DataAlign             = ADC_DATAALIGN_RIGHT;
    g_adc[inst].Init.NbrOfConversion       = 1;

    g_adc[inst].Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
    g_adc[inst].Init.EOCSelection = ADC_EOC_SINGLE_CONV;
    g_adc[inst].Init.DMAContinuousRequests = DISABLE;

    status = HAL_ADC_Init(&g_adc[inst]);
    if (status != HAL_OK)
        return hwADC_HwError;

    /* This family's HAL does not implement ADC self-calibration. */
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


#if defined(ADC_REGULAR_RANK_1)
    cfg.Rank = ADC_REGULAR_RANK_1;
#else
    cfg.Rank = 1U;
#endif

    cfg.SamplingTime = ADC_SAMPLETIME_480CYCLES;

    if (HAL_ADC_ConfigChannel(&g_adc[inst], &cfg) != HAL_OK)
        return hwADC_HwError;

    return hwADC_OK;
}

#define WLINK_ADC_IRQ_HANDLER ADC_IRQHandler
#define WLINK_ADC_IRQ_NUMBER ADC_IRQn

#if defined(ADC1_BASE) || defined(ADC2_BASE) || defined(ADC3_BASE)
void WLINK_ADC_IRQ_HANDLER(void)
{
#if defined(ADC1_BASE)
    if (s_adc_ready[hwADC_Instance_1])
        HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_1]);
#endif
#if defined(ADC2_BASE)
    if (s_adc_ready[hwADC_Instance_2])
        HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_2]);
#endif
#if defined(ADC3_BASE)
    if (s_adc_ready[hwADC_Instance_3])
        HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_3]);
#endif
}
#endif

void ADC_NVIC_Init(void)
{
#if defined(ADC1_BASE) || defined(ADC2_BASE) || defined(ADC3_BASE)
    HAL_NVIC_SetPriority(WLINK_ADC_IRQ_NUMBER, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
}

void ADC_NVIC_DeInit(void)
{
#if defined(ADC1_BASE) || defined(ADC2_BASE) || defined(ADC3_BASE)
    HAL_NVIC_DisableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
}

#endif // STM32F2
