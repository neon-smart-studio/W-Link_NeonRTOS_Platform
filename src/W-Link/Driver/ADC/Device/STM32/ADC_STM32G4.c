#include <stdbool.h>
#include <stdint.h>

#include "soc.h"

#include "ADC/ADC.h"

#ifdef STM32G4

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
        case hwADC_Instance_2: return 1U;
#endif
#if defined(ADC3_BASE)
        case hwADC_Instance_3: return 3U;
#endif
#if defined(ADC4_BASE)
        case hwADC_Instance_4: return 3U;
#endif
#if defined(ADC5_BASE)
        case hwADC_Instance_5: return 3U;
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
#if defined(ADC4_BASE)
        case hwADC_Instance_4: return ADC4;
#endif
#if defined(ADC5_BASE)
        case hwADC_Instance_5: return ADC5;
#endif
        default: return 0;
    }
}

static void WLink_ADC_EnableBusClock(unsigned group)
{
    switch (group)
    {
#if defined(ADC1_BASE) || defined(ADC2_BASE)
        case 1U:
            __HAL_RCC_ADC12_CLK_ENABLE();
            break;
#endif
#if defined(ADC3_BASE) || defined(ADC4_BASE) || defined(ADC5_BASE)
        case 3U:
            __HAL_RCC_ADC345_CLK_ENABLE();
            break;
#endif
        default: break;
    }
}

static void WLink_ADC_DisableBusClock(unsigned group)
{
    switch (group)
    {
#if defined(ADC1_BASE) || defined(ADC2_BASE)
        case 1U:
            __HAL_RCC_ADC12_CLK_DISABLE();
            break;
#endif
#if defined(ADC3_BASE) || defined(ADC4_BASE) || defined(ADC5_BASE)
        case 3U:
            __HAL_RCC_ADC345_CLK_DISABLE();
            break;
#endif
        default: break;
    }
}

/* HCLK/4 is deliberately conservative. These parts support a
 * synchronous conversion clock: do not change RCC peripheral muxes. */
static HAL_StatusTypeDef ADC_PrepareKernelClock(hwADC_Instance inst)
{
    const uint32_t hz = HAL_RCC_GetHCLKFreq();
    if (hz < 4U || hz > 45000000U * 4U)
        return HAL_ERROR;
    g_adc[inst].Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4;
    return HAL_OK;
}

static uint32_t ADC_Channel_To_HAL(hwADC_Channel_Index ch)
{
    switch (ch) {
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
        case hwADC_Channel_Index_16: return ADC_CHANNEL_16;
        case hwADC_Channel_Index_17: return ADC_CHANNEL_17;
        case hwADC_Channel_Index_18: return ADC_CHANNEL_18;
        default:
            return 0;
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
    g_adc[inst].Init.GainCompensation      = 0;
    g_adc[inst].Init.ScanConvMode          = ADC_SCAN_DISABLE;
    g_adc[inst].Init.EOCSelection          = ADC_EOC_SINGLE_CONV;
    g_adc[inst].Init.LowPowerAutoWait      = DISABLE;
    g_adc[inst].Init.ContinuousConvMode    = DISABLE;
    g_adc[inst].Init.NbrOfConversion       = 1;
    g_adc[inst].Init.DiscontinuousConvMode = DISABLE;
    g_adc[inst].Init.ExternalTrigConv      = ADC_SOFTWARE_START;
    g_adc[inst].Init.ExternalTrigConvEdge  = ADC_EXTERNALTRIGCONVEDGE_NONE;
    g_adc[inst].Init.DMAContinuousRequests = DISABLE;
    g_adc[inst].Init.Overrun               = ADC_OVR_DATA_OVERWRITTEN;
    g_adc[inst].Init.OversamplingMode      = DISABLE;


    status = HAL_ADC_Init(&g_adc[inst]);
    if (status != HAL_OK)
        return hwADC_HwError;

    status = HAL_ADCEx_Calibration_Start(&g_adc[inst], ADC_SINGLE_ENDED);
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

    if (cfg.Channel == 0 && ch != hwADC_Channel_Index_0)
    {
        return hwADC_InvalidParameter;
    }

    cfg.Rank         = ADC_REGULAR_RANK_1;
    cfg.SamplingTime = ADC_SAMPLETIME_247CYCLES_5;
    cfg.SingleDiff   = ADC_SINGLE_ENDED;
    cfg.OffsetNumber = ADC_OFFSET_NONE;
    cfg.Offset       = 0;

    if (HAL_ADC_ConfigChannel(&g_adc[inst], &cfg) != HAL_OK)
        return hwADC_HwError;

    return hwADC_OK;
}

#if defined(ADC2_BASE)
#define WLINK_ADC_IRQ_HANDLER ADC1_2_IRQHandler
#define WLINK_ADC_IRQ_NUMBER ADC1_2_IRQn
#else
#define WLINK_ADC_IRQ_HANDLER ADC1_IRQHandler
#define WLINK_ADC_IRQ_NUMBER ADC1_IRQn
#endif

#if defined(ADC1_BASE) || defined(ADC2_BASE)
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
}
#endif

#if defined(ADC3_BASE)
void ADC3_IRQHandler(void)
{
#if defined(ADC3_BASE)
    if (s_adc_ready[hwADC_Instance_3])
        HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_3]);
#endif
}
#endif

#if defined(ADC4_BASE)
void ADC4_IRQHandler(void)
{
#if defined(ADC4_BASE)
    if (s_adc_ready[hwADC_Instance_4])
        HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_4]);
#endif
}
#endif

#if defined(ADC5_BASE)
void ADC5_IRQHandler(void)
{
#if defined(ADC5_BASE)
    if (s_adc_ready[hwADC_Instance_5])
        HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_5]);
#endif
}
#endif

void ADC_NVIC_Init(void)
{
#if defined(ADC1_BASE) || defined(ADC2_BASE)
    HAL_NVIC_SetPriority(WLINK_ADC_IRQ_NUMBER, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
#if defined(ADC3_BASE)
    HAL_NVIC_SetPriority(ADC3_IRQn, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(ADC3_IRQn);
#endif
#if defined(ADC4_BASE)
    HAL_NVIC_SetPriority(ADC4_IRQn, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(ADC4_IRQn);
#endif
#if defined(ADC5_BASE)
    HAL_NVIC_SetPriority(ADC5_IRQn, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(ADC5_IRQn);
#endif
}

void ADC_NVIC_DeInit(void)
{
#if defined(ADC1_BASE) || defined(ADC2_BASE)
    HAL_NVIC_DisableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
#if defined(ADC3_BASE)
    HAL_NVIC_DisableIRQ(ADC3_IRQn);
#endif
#if defined(ADC4_BASE)
    HAL_NVIC_DisableIRQ(ADC4_IRQn);
#endif
#if defined(ADC5_BASE)
    HAL_NVIC_DisableIRQ(ADC5_IRQn);
#endif
}

#endif // STM32G4
