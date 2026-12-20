#include "idle-stm32wl.h"
#include "configuration.h"
#include <stm32wlxx_hal.h>

#if STM32WL_STOP0_IDLE
#include "SerialConsole.h"
#include "gps/RTC.h"
#include <STM32LowPower.h>
#include <stm32wlxx_ll_exti.h>
#include <stm32wlxx_ll_rcc.h>
#endif

using namespace stm32wlIdle;

namespace
{

#if STM32WL_STOP0_IDLE
bool stopReady;
USART_TypeDef *consoleUart;
TickToMs tickToMs;

// Bounded stand-in for HAL's tick-based timeouts, which cannot run while SysTick is stopped.
template <typename Ready> bool spinUntil(Ready ready)
{
    for (uint32_t i = 0; i < 20000; i++) {
        if (ready())
            return true;
    }
    return false;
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

bool startLptim()
{
    __HAL_RCC_LPTIM1_CONFIG(RCC_LPTIM1CLKSOURCE_LSE);
    __HAL_RCC_LPTIM1_CLK_ENABLE();
    __HAL_RCC_LPTIM1_FORCE_RESET();
    __HAL_RCC_LPTIM1_RELEASE_RESET();

    LPTIM1->CFGR = LPTIM_CFGR_PRESC_2; // /16, software start, no preload
    LPTIM1->IER = LPTIM_IER_CMPMIE;    // only writable while disabled; never disabled again (ES0506 2.5.1)
    LPTIM1->CR = LPTIM_CR_ENABLE;
    LPTIM1->ARR = COUNTER_MASK;
    if (!spinUntil([] { return (LPTIM1->ISR & LPTIM_ISR_ARROK) != 0; }))
        return false;
    LPTIM1->CMP = 0;
    if (!spinUntil([] { return (LPTIM1->ISR & LPTIM_ISR_CMPOK) != 0; }))
        return false;
    LPTIM1->CR = LPTIM_CR_ENABLE | LPTIM_CR_CNTSTRT;

    uint32_t now;
    if (!spinUntil([&now] { return readCounter(now) && now != 0; }))
        return false; // never started counting: no LSE reaching the timer

    HAL_NVIC_SetPriority(LPTIM1_IRQn, 15, 0);
    HAL_NVIC_EnableIRQ(LPTIM1_IRQn);
    return true;
}

// Moves the console UART onto HSI16 with an RXNE wake-up, so a start bit can wake the core from Stop and the byte
// still be received. Returns the UART, or nullptr if it is not one that can.
USART_TypeDef *prepareConsoleWake()
{
    USART_TypeDef *uart = Serial.getHandle()->Instance;
    uint32_t extiLine;
    if (uart == LPUART1)
        extiLine = LL_EXTI_LINE_28;
    else if (uart == USART1)
        extiLine = LL_EXTI_LINE_26;
    else if (uart == USART2)
        extiLine = LL_EXTI_LINE_27;
    else
        return nullptr;

    LowPower.enableWakeupFrom(&Serial, nullptr);
    const bool onHsi = uart == LPUART1  ? __HAL_RCC_GET_LPUART1_SOURCE() == RCC_LPUART1CLKSOURCE_HSI
                       : uart == USART1 ? __HAL_RCC_GET_USART1_SOURCE() == RCC_USART1CLKSOURCE_HSI
                                        : __HAL_RCC_GET_USART2_SOURCE() == RCC_USART2CLKSOURCE_HSI;
    if (!onHsi)
        return nullptr;
    LL_EXTI_EnableIT_0_31(extiLine);
    return uart;
}

// An enabled interrupt (or SysTick) is pending: a Stop now would end at once.
bool interruptPending()
{
    return (SCB->ICSR & (SCB_ICSR_ISRPENDING_Msk | SCB_ICSR_PENDSTSET_Msk)) != 0;
}

bool uartIdle(USART_TypeDef *uart)
{
    return (uart->ISR & (USART_ISR_TC | USART_ISR_BUSY)) == USART_ISR_TC;
}

bool otherUartEnabled()
{
    for (USART_TypeDef *uart : {USART1, USART2, LPUART1}) {
        if (uart != consoleUart && (uart->CR1 & USART_CR1_UE))
            return true;
    }
    return false;
}

// LowPower.begin() selects HSI16 as the Stop wake-up clock. Step back up to the MSI range the core ran at, which
// is no bigger a jump than the 4 -> 48 MHz one SystemClock_Config() makes at boot (ES0506 2.2.6).
bool restoreSysclk(bool hsiWasOn)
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
    bool irqsMasked() { return __get_PRIMASK() != 0; }
    void maskIrqs() { __disable_irq(); }
    void unmaskIrqs()
    {
        __enable_irq();
        __ISB();
    }
    void busyDelay(uint32_t msec) { delay(msec); }
    void sleep()
    {
        __DSB();
        __WFI(); // SLEEPDEEP is clear here: HAL_PWREx_EnterSTOP0Mode() clears it on the way out
    }

#if STM32WL_STOP0_IDLE
    bool stopAllowed()
    {
        // ES0506 2.2.10: a debugger halt during deepsleep hard-faults.
        if (!stopReady || (CoreDebug->DHCSR & CoreDebug_DHCSR_C_DEBUGEN_Msk))
            return false;
        // A UART wake-up at 115200 baud can lose the waking byte, so stay awake for a connected serial client; a new
        // client's wake-up preamble absorbs the loss.
        if (console && console->isConnected())
            return false;
        if (Serial.available() || Serial.availableForWrite() != SERIAL_TX_BUFFER_SIZE - 1 || !uartIdle(consoleUart))
            return false;
        return !otherUartEnabled() && LL_RCC_GetSysClkSource() == LL_RCC_SYS_CLKSOURCE_STATUS_MSI;
    }

    bool stop(uint32_t ticks)
    {
        // Start on a counter edge: the Stop is then timed in whole ticks without recounting SysTick time, and CMP
        // writes land a tick apart, past their 3-LSE-cycle latency, without clearing CMPOK (ES0506 2.5.3).
        uint32_t first, before;
        if (!readCounter(first) || !spinUntil([&] { return interruptPending() || (readCounter(before) && before != first); }) ||
            interruptPending())
            return false;
        const uint32_t cmp = stopCompare(before, ticks);
        LPTIM1->CMP = cmp;

        // SysTick stops so the LPTIM alone times the Stop, and because ES0506 2.2.9 forbids it running into deepsleep.
        const uint32_t sysTickCtrl = SysTick->CTRL;
        SysTick->CTRL = sysTickCtrl & ~SysTick_CTRL_ENABLE_Msk;
        const bool hsiWasOn = READ_BIT(RCC->CR, RCC_CR_HSION) != 0;
        SET_BIT(consoleUart->CR1, USART_CR1_UESM);

        HAL_PWREx_EnterSTOP0Mode(PWR_STOPENTRY_WFI);

        CLEAR_BIT(consoleUart->CR1, USART_CR1_UESM);
        const bool clockOk = restoreSysclk(hsiWasOn);
        uint32_t after;
        const bool counted = readCounter(after);
        if (counted)
            uwTick += stopMillis(tickToMs, before, cmp, after);
        if (clockOk) {
            SysTick->CTRL = sysTickCtrl;
        } else {
            SystemCoreClockUpdate(); // keep SysTick right on whatever clock we were left on
            HAL_InitTick(uwTickPrio);
        }
        if (!clockOk || !counted)
            stopReady = false;
        return true;
    }
#else
    bool stopAllowed() { return false; }
    bool stop(uint32_t) { return false; }
#endif
};

} // namespace

#if STM32WL_STOP0_IDLE
extern "C" void LPTIM1_IRQHandler(void)
{
    LPTIM1->ICR = LPTIM_ICR_CMPMCF; // the one enabled interrupt, so the one flag cleared (ES0506 2.5.3)
}
#endif

void stm32wlIdleInit()
{
#if STM32WL_STOP0_IDLE
    // restoreSysclk() only knows how to return to an MSI system clock without the PLL.
    if (!stm32wlRtcAvailable() || LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_MSI || LL_RCC_PLL_IsReady()) {
        LOG_WARN("STM32WL: Stop 0 idle unavailable, using Sleep");
        return;
    }
    consoleUart = prepareConsoleWake();
    if (!consoleUart || !startLptim()) {
        LOG_WARN("STM32WL: Stop 0 wake-up setup failed, using Sleep");
        return;
    }
    LL_EXTI_EnableIT_0_31(LL_EXTI_LINE_29);  // LPTIM1
    LL_EXTI_EnableIT_32_63(LL_EXTI_LINE_44); // sub-GHz radio IRQ
    stopReady = true;
    LOG_INFO("STM32WL: Stop 0 idle enabled");
#endif
}

bool stm32wlIdleWait(uint32_t msec, volatile bool &signaled)
{
    Hw hw;
    return wait(hw, msec, signaled);
}
