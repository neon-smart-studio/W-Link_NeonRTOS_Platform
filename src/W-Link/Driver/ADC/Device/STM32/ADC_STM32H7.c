#include <stdbool.h>
#include <stdint.h>

#include "soc.h"

#include "ADC/ADC.h"

#ifdef STM32H7

#include "ADC_STM32.h"

ADC_HandleTypeDef g_adc[hwADC_Instance_MAX];

/* The HAL frequency helper may report the calculated PLL frequency even
 * when the particular P/R output is gated. Check that gate as well. */
static uint32_t ADC_GetKernelClockHz(void)
{
    const uint32_t source = __HAL_RCC_GET_ADC_SOURCE();

#if defined(RCC_PLLCFGR_DIVP2EN)
    if (source == RCC_ADCCLKSOURCE_PLL2 && (RCC->PLLCFGR & RCC_PLLCFGR_DIVP2EN) == 0U)
    {
        return 0U;
    }
#endif

#if defined(RCC_PLLCFGR_DIVR3EN)
    if (source == RCC_ADCCLKSOURCE_PLL3 && (RCC->PLLCFGR & RCC_PLLCFGR_DIVR3EN) == 0U)
    {
        return 0U;
    }
#endif

    return HAL_RCCEx_GetPeriphCLKFreq(RCC_PERIPHCLK_ADC);
}

static bool ADC_CKPER_IsReady(void)
{
    switch (__HAL_RCC_GET_CLKP_SOURCE())
    {
        case RCC_CLKPSOURCE_HSI:
            return (RCC->CR & RCC_CR_HSIRDY) != 0U;
        case RCC_CLKPSOURCE_HSE:
            return (RCC->CR & RCC_CR_HSERDY) != 0U;
        case RCC_CLKPSOURCE_CSI:
            return (RCC->CR & RCC_CR_CSIRDY) != 0U;
        default:
            return false;
    }
}

/* ADCSEL is shared. Preserve a working system-clock configuration.
 * On the PD-4IE, if the selected PLL output is unavailable, use the
 * already-running CKPER source. If CKPER itself is unavailable, start HSI
 * and route CKPER to HSI. Do not change SYSCLK, PLL2 or PLL3 settings.
 *
 * Call only from the serialized W-Link ADC initialization path, before
 * starting conversion. Never change the shared mux while another ADC
 * instance is initialized. */
static HAL_StatusTypeDef ADC_PrepareKernelClock(hwADC_Instance inst)
{
    uint32_t hz = ADC_GetKernelClockHz();

    if (hz != 0U)
        return HAL_OK;

    for (unsigned i = 0U; i < (unsigned)hwADC_Instance_MAX; ++i)
    {
        if (i != (unsigned)inst && ADC_Instance_Init_Status[i])
        {
            return HAL_ERROR;
        }
    }

    if (!ADC_CKPER_IsReady())
    {
        /* HSI is independent of the existing system PLL. Retain its
         * configured divider and trim. Bounded wait also works before
         * the RTOS tick is running. */
        SET_BIT(RCC->CR, RCC_CR_HSION);

        uint32_t remaining = 1000000U;
        while ((RCC->CR & RCC_CR_HSIRDY) == 0U)
        {
            if (--remaining == 0U)
            {
                return HAL_TIMEOUT;
            }
        }

        /* Only change CKPER when its previous source was unavailable. */
        if (__HAL_RCC_GET_CLKP_SOURCE() != RCC_CLKPSOURCE_HSI)
            __HAL_RCC_CLKP_CONFIG(RCC_CLKPSOURCE_HSI);
    }

    RCC_PeriphCLKInitTypeDef clk = {0};
    clk.PeriphClockSelection = RCC_PERIPHCLK_ADC;
    clk.AdcClockSelection = RCC_ADCCLKSOURCE_CLKP;

    HAL_StatusTypeDef result = HAL_RCCEx_PeriphCLKConfig(&clk);

    if (result != HAL_OK)
    {
        return result;
    }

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
        case hwADC_Channel_Index_19: return ADC_CHANNEL_19;
        default: return 0;
    }
}

#if defined(ADC1_BASE) || defined(ADC2_BASE)
void ADC_IRQHandler(void)
{
#if defined(ADC1_BASE)
    HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_1]);
#endif

#if defined(ADC2_BASE)
    HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_2]);
#endif
}
#endif

#if defined(ADC3_BASE)
void ADC3_IRQHandler(void)
{
    HAL_ADC_IRQHandler(&g_adc[hwADC_Instance_3]);
}
#endif

hwADC_OpResult ADC_Instance_Init(hwADC_Instance inst)
{
    if (inst >= hwADC_Instance_MAX)
    {
        return hwADC_InvalidParameter;
    }

    /* Validate instance before selecting or enabling any clock. */
    switch (inst)
    {
#if defined(ADC1_BASE)
        case hwADC_Instance_1:
            g_adc[inst].Instance = ADC1;
            break;
#endif

#if defined(ADC2_BASE)
        case hwADC_Instance_2:
            g_adc[inst].Instance = ADC2;
            break;
#endif

#if defined(ADC3_BASE)
        case hwADC_Instance_3:
            g_adc[inst].Instance = ADC3;
            break;
#endif
        default:
            return hwADC_InvalidParameter;
    }

    /* Configure/check the conversion clock before HAL_ADC_Init. */
    HAL_StatusTypeDef status = ADC_PrepareKernelClock(inst);
    if (status != HAL_OK)
        return hwADC_HwError;

    /* Enable the AHB register interface separately from the kernel clock. */
    switch (inst)
    {
#if defined(ADC1_BASE)
        case hwADC_Instance_1:
            __HAL_RCC_ADC12_CLK_ENABLE();
            break;
#endif
#if defined(ADC2_BASE)
        case hwADC_Instance_2:
            __HAL_RCC_ADC12_CLK_ENABLE();
            break;
#endif
#if defined(ADC3_BASE)
        case hwADC_Instance_3:
            __HAL_RCC_ADC3_CLK_ENABLE();
            break;
#endif
        default:
            return hwADC_InvalidParameter;
    }

    g_adc[inst].Init.ClockPrescaler           = ADC_CLOCK_ASYNC_DIV4;
    g_adc[inst].Init.Resolution               = ADC_RESOLUTION_12B;
    g_adc[inst].Init.ScanConvMode             = ADC_SCAN_DISABLE;
    g_adc[inst].Init.EOCSelection             = ADC_EOC_SINGLE_CONV;
    g_adc[inst].Init.LowPowerAutoWait         = DISABLE;
    g_adc[inst].Init.ContinuousConvMode       = DISABLE;
    g_adc[inst].Init.NbrOfConversion          = 1;
    g_adc[inst].Init.DiscontinuousConvMode    = DISABLE;
    g_adc[inst].Init.ExternalTrigConv         = ADC_SOFTWARE_START;
    g_adc[inst].Init.ExternalTrigConvEdge     = ADC_EXTERNALTRIGCONVEDGE_NONE;
    g_adc[inst].Init.Overrun                  = ADC_OVR_DATA_OVERWRITTEN;
    g_adc[inst].Init.ConversionDataManagement = ADC_CONVERSIONDATA_DR;
    g_adc[inst].Init.LeftBitShift              = ADC_LEFTBITSHIFT_NONE;
    g_adc[inst].Init.OversamplingMode          = DISABLE;

    status = HAL_ADC_Init(&g_adc[inst]);
    if (status != HAL_OK)
    {
        return hwADC_HwError;
    }

    status = HAL_ADCEx_Calibration_Start(&g_adc[inst],
                                       ADC_CALIB_OFFSET,
                                       ADC_SINGLE_ENDED);
    if (status != HAL_OK)
    {
        return hwADC_HwError;
    }

    return hwADC_OK;
}

hwADC_OpResult ADC_Instance_DeInit(hwADC_Instance inst)
{
    if (inst >= hwADC_Instance_MAX)
    {
        return hwADC_InvalidParameter;
    }

    HAL_ADC_DeInit(&g_adc[inst]);

    switch (inst)
    {
#if defined(ADC1_BASE) || defined(ADC2_BASE)
#if defined(ADC1_BASE)
        case hwADC_Instance_1:
#endif
#if defined(ADC2_BASE)
        case hwADC_Instance_2:
#endif
#if defined(ADC1_BASE) && defined(ADC2_BASE)
            if(!ADC_Instance_Init_Status[hwADC_Instance_1] && !ADC_Instance_Init_Status[hwADC_Instance_2])
#endif
            {
                __HAL_RCC_ADC12_CLK_DISABLE();
            }
            break;
#endif

#if defined(ADC3_BASE)
        case hwADC_Instance_3:
            __HAL_RCC_ADC3_CLK_DISABLE();
            break;
#endif
    }

    return hwADC_OK;
}

hwADC_OpResult ADC_ConfigChannel(hwADC_Instance inst, hwADC_Channel_Index ch)
{
    if (inst >= hwADC_Instance_MAX || ch >= hwADC_Channel_Index_MAX)
    {
        return hwADC_InvalidParameter;
    }

    ADC_ChannelConfTypeDef cfg = {0};

    cfg.Channel = ADC_Channel_To_HAL(ch);
    if (cfg.Channel == 0 && ch != hwADC_Channel_Index_0)
    {
        return hwADC_InvalidParameter;
    }

    cfg.Rank         = ADC_REGULAR_RANK_1;
    cfg.SamplingTime = ADC_SAMPLETIME_810CYCLES_5;
    cfg.SingleDiff = ADC_SINGLE_ENDED;
    cfg.OffsetNumber = ADC_OFFSET_NONE;
    cfg.Offset = 0;

    if (HAL_ADC_ConfigChannel(&g_adc[inst], &cfg) != HAL_OK)
    {
        return hwADC_HwError;
    }

    return hwADC_OK;
}

void ADC_NVIC_Init(void)
{
#if defined(ADC1_BASE) || defined(ADC2_BASE)
    HAL_NVIC_SetPriority(ADC_IRQn, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(ADC_IRQn);
#endif

#if defined(ADC3_BASE)
    HAL_NVIC_SetPriority(ADC3_IRQn, ADC_IRQ_NVIC_PRIORITY, ADC_IRQ_NVIC_SUB_PRIORITY);
    HAL_NVIC_EnableIRQ(ADC3_IRQn);
#endif
}

void ADC_NVIC_DeInit(void)
{
#if defined(ADC1_BASE) || defined(ADC2_BASE)
    HAL_NVIC_DisableIRQ(ADC_IRQn);
#endif

#if defined(ADC3_BASE)
    HAL_NVIC_DisableIRQ(ADC3_IRQn);
#endif
}

#endif // STM32H7
