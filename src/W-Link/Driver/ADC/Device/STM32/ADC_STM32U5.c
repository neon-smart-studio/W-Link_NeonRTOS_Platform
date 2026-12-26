#include <stdbool.h>
#include <stdint.h>

#include "soc.h"

#include "ADC/ADC.h"

#ifdef STM32U5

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
#if defined(ADC4_BASE)
        case hwADC_Instance_4: return 4U;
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
#if defined(ADC2_BASE)
        case hwADC_Instance_2: return ADC2;
#endif
#if defined(ADC4_BASE)
        case hwADC_Instance_4: return ADC4;
#endif
        default: return 0;
    }
}

static void WLink_ADC_EnableBusClock(unsigned group)
{
    switch (group)
    {
#if defined(ADC1_BASE) || defined(ADC2_BASE)
        case 1U: __HAL_RCC_ADC12_CLK_ENABLE(); break;
#endif
#if defined(ADC4_BASE)
        case 4U: __HAL_RCC_ADC4_CLK_ENABLE(); break;
#endif
        default: break;
    }
}

static void WLink_ADC_DisableBusClock(unsigned group)
{
    switch (group)
    {
#if defined(ADC1_BASE) || defined(ADC2_BASE)
        case 1U: __HAL_RCC_ADC12_CLK_DISABLE(); break;
#endif
#if defined(ADC4_BASE)
        case 4U: __HAL_RCC_ADC4_CLK_DISABLE(); break;
#endif
        default: break;
    }
}

/* The async ADC kernel clock is separate from its peripheral gate.
 * Preserve a working clock source. Fall back to HCLK only if unavailable.
 * U5 ADCDACSEL is shared with DAC; coordinate any separate DAC driver. */
static uint32_t ADC_GetKernelClockHz(void)
{
#if defined(RCC_PLL2CFGR_PLL2REN)
    if (__HAL_RCC_GET_ADCDAC_SOURCE() == RCC_ADCDACCLKSOURCE_PLL2)
    {
        if ((RCC->PLL2CFGR & RCC_PLL2CFGR_PLL2REN) == 0U)
            return 0U;
#if defined(RCC_CR_PLL2RDY)
        if ((RCC->CR & RCC_CR_PLL2RDY) == 0U)
            return 0U;
#endif
    }
#endif
    return HAL_RCCEx_GetPeriphCLKFreq(RCC_PERIPHCLK_ADCDAC);
}

static uint32_t ADC_PrescalerDivisor(uint32_t prescaler)
{
    switch (prescaler)
    {
        case ADC_CLOCK_ASYNC_DIV1: return 1U;
        case ADC_CLOCK_ASYNC_DIV2: return 2U;
        case ADC_CLOCK_ASYNC_DIV4: return 4U;
        case ADC_CLOCK_ASYNC_DIV8: return 8U;
        case ADC_CLOCK_ASYNC_DIV12: return 12U;
        case ADC_CLOCK_ASYNC_DIV16: return 16U;
        default: return 0U;
    }
}

/* Conservative low-rate driver design range, not a datasheet limit. */
#ifndef WLINK_ADC_MAX_CLOCK_HZ
#define WLINK_ADC_MAX_CLOCK_HZ 20000000U
#endif

static bool ADC_PrescalerIsValid(uint32_t hz, uint32_t prescaler)
{
    const uint32_t div = ADC_PrescalerDivisor(prescaler);
    return div != 0U && hz >= 1000000U * div &&
           (uint64_t)hz <= (uint64_t)WLINK_ADC_MAX_CLOCK_HZ * div;
}

static bool ADC_ClockIsValid(hwADC_Instance inst)
{
    return ADC_PrescalerIsValid(ADC_GetKernelClockHz(), g_adc[inst].Init.ClockPrescaler);
}

static HAL_StatusTypeDef ADC_PrepareKernelClock(hwADC_Instance inst)
{
    uint32_t hz = ADC_GetKernelClockHz();
    if (hz == 0U)
    {
        /* ADCDACSEL (U5) is common even across different ADC clock gates. */
        for (unsigned i = 0U; i < (unsigned)hwADC_Instance_MAX; ++i)
            if (i != (unsigned)inst && s_adc_clocked[i])
                return HAL_ERROR;

        RCC_PeriphCLKInitTypeDef clk = {0};
        clk.PeriphClockSelection = RCC_PERIPHCLK_ADCDAC;
        clk.AdcDacClockSelection = RCC_ADCDACCLKSOURCE_HCLK;
        HAL_StatusTypeDef status = HAL_RCCEx_PeriphCLKConfig(&clk);
        if (status != HAL_OK)
            return status;
        hz = ADC_GetKernelClockHz();
    }

    /* ADC1/2 share a common prescaler; ADC4 has an independent gate/group.
     * Never alter the common prescaler of an initialized peer. */
    for (unsigned i = 0U; i < (unsigned)hwADC_Instance_MAX; ++i)
        if (i != (unsigned)inst && s_adc_clocked[i] &&
            ADC_ClockGroup((hwADC_Instance)i) == ADC_ClockGroup(inst))
        {
            if (!s_adc_ready[i] ||
                !ADC_PrescalerIsValid(hz, g_adc[i].Init.ClockPrescaler))
                return HAL_ERROR;
            g_adc[inst].Init.ClockPrescaler = g_adc[i].Init.ClockPrescaler;
            return HAL_OK;
        }

    /* Keep /4 where possible, use smaller divisors for slow sources,
     * and larger divisors for fast system clocks. */
    static const uint32_t choices[] = {
        ADC_CLOCK_ASYNC_DIV4, ADC_CLOCK_ASYNC_DIV8, ADC_CLOCK_ASYNC_DIV12,
        ADC_CLOCK_ASYNC_DIV16, ADC_CLOCK_ASYNC_DIV2, ADC_CLOCK_ASYNC_DIV1
    };
    for (unsigned i = 0U; i < sizeof(choices) / sizeof(choices[0]); ++i)
        if (ADC_PrescalerIsValid(hz, choices[i]))
        {
            g_adc[inst].Init.ClockPrescaler = choices[i];
            return HAL_OK;
        }
    return HAL_ERROR;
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
    g_adc[inst].Init.ContinuousConvMode    = DISABLE;
    g_adc[inst].Init.NbrOfConversion       = 1;
    g_adc[inst].Init.DiscontinuousConvMode = DISABLE;
    g_adc[inst].Init.ExternalTrigConv      = ADC_SOFTWARE_START;
    g_adc[inst].Init.ExternalTrigConvEdge  = ADC_EXTERNALTRIGCONVEDGE_NONE;
    g_adc[inst].Init.DMAContinuousRequests = DISABLE;
    g_adc[inst].Init.Overrun = ADC_OVR_DATA_OVERWRITTEN;

    g_adc[inst].Init.OversamplingMode = DISABLE;
    if (inst == hwADC_Instance_4)
    {
        /* ADC4 has a different sequencer, sample-time selector and low-power fields. */
        g_adc[inst].Init.ScanConvMode = ADC4_SCAN_DISABLE;
        g_adc[inst].Init.LowPowerAutoPowerOff = ADC_LOW_POWER_NONE;
        g_adc[inst].Init.SamplingTimeCommon1 = ADC4_SAMPLETIME_814CYCLES_5;
        g_adc[inst].Init.SamplingTimeCommon2 = ADC4_SAMPLETIME_814CYCLES_5;
        g_adc[inst].Init.TriggerFrequencyMode = ADC_TRIGGER_FREQ_LOW;
        g_adc[inst].Init.VrefProtection = ADC_VREF_PPROT_NONE;
    }
    else
    {
        g_adc[inst].Init.LeftBitShift = ADC_LEFTBITSHIFT_NONE;
        g_adc[inst].Init.ConversionDataManagement = ADC_CONVERSIONDATA_DR;
    }

    status = HAL_ADC_Init(&g_adc[inst]);
    if (status != HAL_OK)
        return hwADC_HwError;

    /* The BSP/HAL MSP hook can change the clock tree during HAL_ADC_Init. */
    if (!ADC_ClockIsValid(inst))
    {
        return hwADC_HwError;
    }

    status = HAL_ADCEx_Calibration_Start(&g_adc[inst], ADC_CALIB_OFFSET, ADC_SINGLE_ENDED);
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


    if (inst == hwADC_Instance_4)
    {
        /* ADC4 exposes channel numbers 0..18; ADC12 has a longer channel map. */
        if ((unsigned)ch > (unsigned)hwADC_Channel_Index_18)
            return hwADC_InvalidParameter;
        cfg.Rank = ADC4_REGULAR_RANK_1;
        cfg.SamplingTime = ADC4_SAMPLINGTIME_COMMON_1;
    }
    else
    {
        cfg.Rank = ADC_REGULAR_RANK_1;
        cfg.SamplingTime = ADC_SAMPLETIME_814CYCLES;
        cfg.SingleDiff = ADC_SINGLE_ENDED;
        cfg.OffsetNumber = ADC_OFFSET_NONE;
        cfg.Offset = 0U;
    }

    if (HAL_ADC_ConfigChannel(&g_adc[inst], &cfg) != HAL_OK)
        return hwADC_HwError;

    return hwADC_OK;
}

#if defined(ADC2_BASE) || defined(STM32U595xx) || defined(STM32U599xx) || \
    defined(STM32U5A5xx) || defined(STM32U5A9xx) || defined(STM32U5F7xx) || \
    defined(STM32U5G7xx) || defined(STM32U5F9xx) || defined(STM32U5G9xx)
#define WLINK_ADC_IRQ_HANDLER ADC1_2_IRQHandler
#define WLINK_ADC_IRQ_NUMBER ADC1_2_IRQn
#else
#define WLINK_ADC_IRQ_HANDLER ADC1_IRQHandler
#define WLINK_ADC_IRQ_NUMBER ADC1_IRQn
#endif

#if defined(WLINK_ADC_IRQ_HANDLER) && (defined(ADC1_BASE) || defined(ADC2_BASE))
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

#if defined(ADC4_BASE)
void ADC4_IRQHandler(void)
{
#if defined(ADC4_BASE)
    if (s_adc_ready[hwADC_Instance_4])
        HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_4]);
#endif
}
#endif

void ADC_NVIC_Init(void)
{
#if defined(WLINK_ADC_IRQ_HANDLER) && (defined(ADC1_BASE) || defined(ADC2_BASE))
    HAL_NVIC_SetPriority(WLINK_ADC_IRQ_NUMBER, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
#if defined(ADC4_BASE)
    HAL_NVIC_SetPriority(ADC4_IRQn, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(ADC4_IRQn);
#endif
}

void ADC_NVIC_DeInit(void)
{
#if defined(WLINK_ADC_IRQ_HANDLER) && (defined(ADC1_BASE) || defined(ADC2_BASE))
    HAL_NVIC_DisableIRQ(WLINK_ADC_IRQ_NUMBER);
#endif
#if defined(ADC4_BASE)
    HAL_NVIC_DisableIRQ(ADC4_IRQn);
#endif
}

#endif // STM32U5
