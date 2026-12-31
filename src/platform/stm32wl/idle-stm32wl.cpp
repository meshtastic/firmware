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
// Set before the reset that follows a failed clock restore; like the other .noinit words in main-stm32wl.cpp it
// survives NVIC_SystemReset() and is lost at power-on, so Stop stays off until the next power cycle.
#define STOP_CLOCK_FAULT_MAGIC 0x5709C10CUL
__attribute__((section(".noinit"), used)) volatile uint32_t g_stopClockFaultMagic;

StopState stopState = StopState::Unavailable;
TickToMs stopTickToMs;
uint32_t sysTickCtrl;
bool hsiWasOn;
TimerClaim timerClaimed;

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
            .debuggerAttached = (CoreDebug->DHCSR & CoreDebug_DHCSR_C_DEBUGEN_Msk) != 0,
            .serialApiEnabled = config.has_lora && config.security.serial_enabled,
            .serialModuleEnabled = moduleConfig.serial.enabled,
            .consoleBusy = consoleBusy(),
            .otherUartEnabled = otherUartEnabled(),
            .sysclkIsMsi = LL_RCC_GetSysClkSource() == LL_RCC_SYS_CLKSOURCE_STATUS_MSI,
        };
        return stopAvailable(*this, stopState, c);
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

    // Each CMP write is waited out on CMPOK before anything else (RM0461 26.4.11). A match on the old CMP may have
    // landed meanwhile; the new one is at least 60 ticks away, so both flags can go. Their interrupts are enabled, so
    // clearing them stays within ES0506 2.5.3, and the NVIC bit is cleared only once the level line has dropped.
    bool armCompare(uint32_t cmp)
    {
        LPTIM1->CMP = cmp;
        if (!spinUntil([] { return (LPTIM1->ISR & LPTIM_ISR_CMPOK) != 0; }))
            return false;
        LPTIM1->ICR = LPTIM_ICR_CMPOKCF | LPTIM_ICR_CMPMCF;
        if (!spinUntil([] { return (LPTIM1->ISR & (LPTIM_ISR_CMPOK | LPTIM_ISR_CMPM)) == 0; }))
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
        if (!restoreSysclk()) {
            g_stopClockFaultMagic = STOP_CLOCK_FAULT_MAGIC;
            NVIC_SystemReset();
        }
    }

    void addMillis(uint32_t ms) { uwTick += ms; }
    TickToMs &tickToMs() { return stopTickToMs; }

    void stopFault()
    {
        stopState = StopState::Released;
        releaseStopTimers(*this, timerClaimed);
    }
    TimerClaim &timerClaim() { return timerClaimed; }

    // ---- start-up and release primitives; what is owned is decided by startStopTimer()/releaseStopTimers() ----
    bool lptimClocked(Lptim t)
    {
        return (t == LPTIM_1 ? __HAL_RCC_LPTIM1_IS_CLK_ENABLED() : __HAL_RCC_LPTIM3_IS_CLK_ENABLED()) != 0;
    }
    void acquireLptim(Lptim t)
    {
        if (t == LPTIM_1) {
            __HAL_RCC_LPTIM1_CONFIG(RCC_LPTIM1CLKSOURCE_LSE);
            __HAL_RCC_LPTIM1_CLK_ENABLE();
            __HAL_RCC_LPTIM1_FORCE_RESET();
            __HAL_RCC_LPTIM1_RELEASE_RESET();
        } else {
            __HAL_RCC_LPTIM3_CONFIG(RCC_LPTIM3CLKSOURCE_LSI);
            __HAL_RCC_LPTIM3_CLK_ENABLE();
            __HAL_RCC_LPTIM3_FORCE_RESET();
            __HAL_RCC_LPTIM3_RELEASE_RESET();
        }
    }
    // ES0506 2.5.1: an LPTIM is stopped by RCC reset, never by clearing ENABLE.
    void releaseLptim(Lptim t)
    {
        if (t == LPTIM_1) {
            __HAL_RCC_LPTIM1_FORCE_RESET();
            __HAL_RCC_LPTIM1_RELEASE_RESET();
            __HAL_RCC_LPTIM1_CLK_DISABLE();
        } else {
            __HAL_RCC_LPTIM3_FORCE_RESET();
            __HAL_RCC_LPTIM3_RELEASE_RESET();
            __HAL_RCC_LPTIM3_CLK_DISABLE();
        }
    }
    static IRQn_Type irqOf(Lptim t) { return t == LPTIM_1 ? LPTIM1_IRQn : LPTIM3_IRQn; }
    bool irqEnabled(Lptim t) { return NVIC_GetEnableIRQ(irqOf(t)) != 0; }
    void enableIrq(Lptim t)
    {
        HAL_NVIC_SetPriority(irqOf(t), 15, 0);
        HAL_NVIC_EnableIRQ(irqOf(t));
    }
    void disableIrq(Lptim t) { HAL_NVIC_DisableIRQ(irqOf(t)); }
    void clearPendingIrq(Lptim t) { HAL_NVIC_ClearPendingIRQ(irqOf(t)); }
    // IWDG forces the LSI on in hardware without LSION, hence LSIRDY as well.
    bool lsiOn() { return READ_BIT(RCC->CSR, RCC_CSR_LSION | RCC_CSR_LSIRDY) != 0; }
    bool startLsi()
    {
        LL_RCC_LSI_Enable();
        return spinUntil([] { return LL_RCC_LSI_IsReady() != 0; });
    }
    void stopLsi() { LL_RCC_LSI_Disable(); }
    bool wakeLineUnmasked(WakeLine l)
    {
        return l == WAKE_RADIO ? LL_EXTI_IsEnabledIT_32_63(LL_EXTI_LINE_44) != 0
                               : LL_EXTI_IsEnabledIT_0_31(l == WAKE_LPTIM1 ? LL_EXTI_LINE_29 : LL_EXTI_LINE_31) != 0;
    }
    void unmaskWakeLine(WakeLine l)
    {
        if (l == WAKE_RADIO)
            LL_EXTI_EnableIT_32_63(LL_EXTI_LINE_44);
        else
            LL_EXTI_EnableIT_0_31(l == WAKE_LPTIM1 ? LL_EXTI_LINE_29 : LL_EXTI_LINE_31);
    }
    void maskWakeLine(WakeLine l)
    {
        if (l == WAKE_RADIO)
            LL_EXTI_DisableIT_32_63(LL_EXTI_LINE_44);
        else
            LL_EXTI_DisableIT_0_31(l == WAKE_LPTIM1 ? LL_EXTI_LINE_29 : LL_EXTI_LINE_31);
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
    // LPTIM3 free-runs on the LSI, independent of the LSE, and its reload match wakes the core every BACKSTOP_MS.
    // It is never reprogrammed, so it needs no CMP synchronisation (RM0461 26.4.3: wakes from Stop 0 and 1).
    bool startBackstop()
    {
        LPTIM3->CFGR = LPTIM_CFGR_PRESC; // /128: 250 Hz from the 32 kHz LSI
        LPTIM3->IER = LPTIM_IER_ARRMIE;
        LPTIM3->CR = LPTIM_CR_ENABLE;
        LPTIM3->ARR = BACKSTOP_MS * 250 / 1000 - 1;
        if (!spinUntil([] { return (LPTIM3->ISR & LPTIM_ISR_ARROK) != 0; }))
            return false;
        LPTIM3->CR = LPTIM_CR_ENABLE | LPTIM_CR_CNTSTRT;
        return true;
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

extern "C" void LPTIM3_IRQHandler(void)
{
    LPTIM3->ICR = LPTIM_ICR_ARRMCF; // the backstop's only interrupt
}
#endif

void stm32wlIdleInit()
{
#if STM32WL_STOP0_IDLE
    const bool clockFault = g_stopClockFaultMagic == STOP_CLOCK_FAULT_MAGIC;
    stopState = initialStopState(
        stm32wlRtcAvailable(), LL_RCC_GetSysClkSource() == LL_RCC_SYS_CLKSOURCE_STATUS_MSI && !LL_RCC_PLL_IsReady(), clockFault);
    if (clockFault) {
        LOG_WARN("STM32WL: clock did not return after a Stop; Stop 0 off until power-on");
    } else if (stopState == StopState::Unavailable) {
        LOG_WARN("STM32WL: Stop 0 idle unavailable, using Sleep");
    } else {
        LOG_INFO("STM32WL: Stop 0 idle allowed while the serial API is disabled");
    }
#endif
}

bool stm32wlIdleWait(uint32_t msec, volatile bool &signaled)
{
    Hw hw;
    return wait(hw, msec, signaled);
}
