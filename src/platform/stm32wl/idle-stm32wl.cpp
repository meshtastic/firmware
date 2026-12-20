#include "idle-stm32wl.h"
#include "configuration.h"
#include <stm32wlxx_hal.h>

#if STM32WL_STOP0_IDLE
#include "SerialConsole.h"
#include "gps/RTC.h"
#include "mesh/NodeDB.h"
#include <stm32wlxx_ll_exti.h>
#include <stm32wlxx_ll_rcc.h>
#endif

using namespace stm32wlIdle;

namespace
{

#if STM32WL_STOP0_IDLE
bool stopReady;
TickToMs stopTickToMs;
uint32_t sysTickCtrl;
bool hsiWasOn;

template <typename Ready> bool spinUntil(Ready ready)
{
    for (uint32_t i = 0; i < SPIN_LIMIT; i++) {
        if (ready())
            return true;
    }
    return false;
}

bool otherUartEnabled()
{
    USART_TypeDef *console = Serial.getHandle()->Instance;
    for (USART_TypeDef *uart : {USART1, USART2, LPUART1}) {
        if (uart != console && (uart->CR1 & USART_CR1_UE))
            return true;
    }
    return false;
}

bool consoleBusy()
{
    const uint32_t isr = Serial.getHandle()->Instance->ISR;
    return Serial.available() || Serial.availableForWrite() != SERIAL_TX_BUFFER_SIZE - 1 ||
           (isr & (USART_ISR_TC | USART_ISR_BUSY)) != USART_ISR_TC;
}

// LowPower.begin() selects HSI16 as the Stop wake-up clock. Step back up to the MSI range the core ran at, which
// is no bigger a jump than the 4 -> 48 MHz one SystemClock_Config() makes at boot (ES0506 2.2.6).
bool restoreSysclk()
{
    if (LL_RCC_GetSysClkSource() == LL_RCC_SYS_CLKSOURCE_STATUS_MSI)
        return true;
    LL_RCC_MSI_Enable();
    if (!spinUntil([] { return LL_RCC_MSI_IsReady() != 0; }))
        return false;
    LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_MSI);
    if (!spinUntil([] { return LL_RCC_GetSysClkSource() == LL_RCC_SYS_CLKSOURCE_STATUS_MSI; }))
        return false;
    if (!hsiWasOn)
        LL_RCC_HSI_Disable();
    return true;
}
#endif

struct Hw {
    uint32_t millis() { return HAL_GetTick(); }
    bool canSleep()
    {
        // Thread mode with nothing masked: otherwise SysTick may never run, and WFI may never return.
        return __get_PRIMASK() == 0 && __get_FAULTMASK() == 0 && __get_BASEPRI() == 0 && __get_IPSR() == 0;
    }
    void maskIrqs() { __disable_irq(); }
    void unmaskIrqs()
    {
        __enable_irq();
        __ISB();
    }
    void sleep()
    {
        __DSB();
        __WFI(); // SLEEPDEEP is clear here: HAL_PWREx_EnterSTOP0Mode() clears it on the way out
    }

#if STM32WL_STOP0_IDLE
    bool stopAllowed()
    {
        const StopConditions c = {
            .timerReady = stopReady,
            .debuggerAttached = (CoreDebug->DHCSR & CoreDebug_DHCSR_C_DEBUGEN_Msk) != 0,
            .serialApiEnabled = config.has_lora && config.security.serial_enabled,
            .serialModuleEnabled = moduleConfig.serial.enabled,
            .consoleBusy = consoleBusy(),
            .otherUartEnabled = otherUartEnabled(),
            .sysclkIsMsi = LL_RCC_GetSysClkSource() == LL_RCC_SYS_CLKSOURCE_STATUS_MSI,
        };
        return stopPermitted(c);
    }

    // RM0461 26.4.14: CNT is only trustworthy once two consecutive reads agree.
    bool readCounter(uint32_t &cnt)
    {
        uint32_t prev = LPTIM1->CNT;
        for (int i = 0; i < 4; i++) {
            const uint32_t now = LPTIM1->CNT;
            if (now == prev) {
                cnt = now;
                return true;
            }
            prev = now;
        }
        return false;
    }

    bool interruptPending() { return (SCB->ICSR & (SCB_ICSR_ISRPENDING_Msk | SCB_ICSR_PENDSTSET_Msk)) != 0; }

    // Also required before deepsleep by ES0506 2.2.9.
    void freezeSysTick()
    {
        sysTickCtrl = SysTick->CTRL;
        SysTick->CTRL = sysTickCtrl & ~SysTick_CTRL_ENABLE_Msk;
    }
    void thawSysTick() { SysTick->CTRL = sysTickCtrl; }

    // Each CMP write is waited out on CMPOK before anything else (RM0461 26.4.11). CMPOK's interrupt is enabled, so
    // clearing it here stays within ES0506 2.5.3; the interrupt it raised is dropped once the flag has gone.
    bool armCompare(uint32_t cmp)
    {
        LPTIM1->CMP = cmp;
        if (!spinUntil([] { return (LPTIM1->ISR & LPTIM_ISR_CMPOK) != 0; }))
            return false;
        LPTIM1->ICR = LPTIM_ICR_CMPOKCF;
        if (!spinUntil([] { return (LPTIM1->ISR & LPTIM_ISR_CMPOK) == 0; }))
            return false;
        HAL_NVIC_ClearPendingIRQ(LPTIM1_IRQn);
        return true;
    }

    void enterStop()
    {
        hsiWasOn = READ_BIT(RCC->CR, RCC_CR_HSION) != 0;
        HAL_PWREx_EnterSTOP0Mode(PWR_STOPENTRY_WFI);
    }

    // A core that cannot get its clock back is reset rather than left running peripherals on clock assumptions that
    // no longer hold.
    void restoreClock()
    {
        if (!restoreSysclk())
            NVIC_SystemReset();
    }

    void addMillis(uint32_t ms) { uwTick += ms; }
    TickToMs &tickToMs() { return stopTickToMs; }

    void stopFault()
    {
        stopReady = false;
        releaseTimer();
    }

    void resetTimer()
    {
        __HAL_RCC_LPTIM1_CONFIG(RCC_LPTIM1CLKSOURCE_LSE);
        __HAL_RCC_LPTIM1_CLK_ENABLE();
        __HAL_RCC_LPTIM1_FORCE_RESET();
        __HAL_RCC_LPTIM1_RELEASE_RESET();
    }
    void configureTimer()
    {
        LPTIM1->CFGR = 0;                                   // undivided, software start, no preload
        LPTIM1->IER = LPTIM_IER_CMPMIE | LPTIM_IER_CMPOKIE; // only writable while disabled
        LPTIM1->CR = LPTIM_CR_ENABLE;
    }
    bool setReload()
    {
        LPTIM1->ARR = COUNTER_MASK; // ARROK's interrupt is off, so the flag is left set, never cleared
        return spinUntil([] { return (LPTIM1->ISR & LPTIM_ISR_ARROK) != 0; });
    }
    bool startCounting()
    {
        LPTIM1->CR = LPTIM_CR_ENABLE | LPTIM_CR_CNTSTRT;
        uint32_t first, edge;
        bool fault = !readCounter(first);
        return !fault && nextEdge(*this, first, edge, false, fault);
    }
    void enableTimerWake()
    {
        HAL_NVIC_SetPriority(LPTIM1_IRQn, 15, 0);
        HAL_NVIC_EnableIRQ(LPTIM1_IRQn);
        LL_EXTI_EnableIT_0_31(LL_EXTI_LINE_29);  // LPTIM1
        LL_EXTI_EnableIT_32_63(LL_EXTI_LINE_44); // sub-GHz radio IRQ
    }
    // ES0506 2.5.1: stop the timer by RCC reset, never by clearing ENABLE.
    void releaseTimer()
    {
        LL_EXTI_DisableIT_0_31(LL_EXTI_LINE_29);
        HAL_NVIC_DisableIRQ(LPTIM1_IRQn);
        __HAL_RCC_LPTIM1_FORCE_RESET();
        __HAL_RCC_LPTIM1_RELEASE_RESET();
        __HAL_RCC_LPTIM1_CLK_DISABLE();
        HAL_NVIC_ClearPendingIRQ(LPTIM1_IRQn);
    }
#else
    bool stopAllowed() { return false; }
    bool readCounter(uint32_t &) { return false; }
    bool interruptPending() { return true; }
    void freezeSysTick() {}
    void thawSysTick() {}
    bool armCompare(uint32_t) { return false; }
    void enterStop() {}
    void restoreClock() {}
    void addMillis(uint32_t) {}
    TickToMs &tickToMs()
    {
        static TickToMs unused;
        return unused;
    }
    void stopFault() {}
#endif
};

} // namespace

#if STM32WL_STOP0_IDLE
extern "C" void LPTIM1_IRQHandler(void)
{
    // Both flags have their interrupts enabled, so both may be cleared (ES0506 2.5.3).
    LPTIM1->ICR = LPTIM1->ISR & (LPTIM_ISR_CMPM | LPTIM_ISR_CMPOK);
}
#endif

void stm32wlIdleInit()
{
#if STM32WL_STOP0_IDLE
    if (!stm32wlRtcAvailable() || LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_MSI || LL_RCC_PLL_IsReady()) {
        LOG_WARN("STM32WL: Stop 0 idle unavailable, using Sleep");
        return;
    }
    Hw hw;
    stopReady = startStopTimer(hw);
    if (stopReady) {
        LOG_INFO("STM32WL: Stop 0 idle enabled; used while the serial API is disabled");
    } else {
        LOG_WARN("STM32WL: Stop 0 wake-up timer failed to start, using Sleep");
    }
#endif
}

bool stm32wlIdleWait(uint32_t msec, volatile bool &signaled)
{
    Hw hw;
    return wait(hw, msec, signaled);
}
