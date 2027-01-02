// RadioLibInterface's contention delay across received frames: setTransmitDelay() and resumeTransmitDelay() in
// src/mesh/RadioLibInterface.cpp.
//
// A relay waits out a random delay before it transmits. A frame that arrives meanwhile must pause that delay, not restart
// it: on a busy channel the relays with the longest windows (strongly heard packets) otherwise keep losing the time they
// already waited, which adds latency and fills the TX queue. When the frame ended less than one slot before the relay's
// turn, a new delay must be drawn, as other nodes can be at the same point and would transmit together.
//
// Regressions guarded: a received frame restarting a relay's delay, the frame's own airtime counting as time waited, a
// delay resumed for another packet, nodes whose turn one frame took transmitting together, a frame that never completes
// leaving a packet stuck, and a node's own or late-window packets taking on the relay behaviour.

#include "MeshRadio.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "RadioLibInterface.h"
#include "Router.h"
#include "TestUtil.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "support/MockMeshService.h"
#include <memory>
#include <string.h>
#include <unity.h>
#include <vector>

namespace
{
constexpr uint32_t T0 = 1000000;
constexpr NodeNum ORIGIN = 0x1001;
constexpr float STRONG_SNR = 9.9f, WEAK_SNR = -19;
constexpr size_t PAYLOAD_LEN = 40;

class FakePhy : public PhysicalLayer
{
  public:
    uint32_t irqFlags = 0;
    uint8_t frame[256] = {};
    size_t frameLen = 0;
    int16_t readState = RADIOLIB_ERR_NONE;

    FakePhy()
    {
        for (uint8_t i = 0; i < sizeof(irqMap) / sizeof(irqMap[0]); i++)
            irqMap[i] = 1UL << i;
    }
    uint32_t getIrqFlags() override { return irqFlags; }
    int16_t clearIrqFlags(uint32_t irq) override
    {
        irqFlags &= ~irq;
        return RADIOLIB_ERR_NONE;
    }
    Module *getMod() override { return nullptr; }
    size_t getPacketLength(bool) override { return frameLen; }
    int16_t readData(uint8_t *data, size_t len) override
    {
        memcpy(data, frame, len);
        irqFlags = 0;
        return readState;
    }
    int16_t startTransmit(const uint8_t *, size_t, uint8_t) override { return RADIOLIB_ERR_NONE; }
    float getSNR() override { return 0; }
    float getRSSI() override { return 0; }
};

struct PhyHolder {
    FakePhy phy;
};

class TestRadio : private PhyHolder, public RadioLibInterface
{
  public:
    bool hearing = false;        // a frame this node can decode is arriving
    bool channelBusy = false;    // what a CAD finds
    bool notifyDuringRx = false; // another ISR_RX is raised while a frame is handled
    bool stagesEarly = false;
    using RadioLibInterface::clampToLateRebroadcastWindow;

    TestRadio() : RadioLibInterface(nullptr, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, &phy)
    {
        sf = 11;
        bw = 250;
        cr = 5;
        slotTimeMsec = computeSlotTimeMsec();
        isReceiving = true;
        enabled = false;
    }

    uint32_t slotMs() const { return slotTimeMsec; }
    uint32_t worstDelay(float snr) { return getTxDelayMsecWeightedWorst(snr); }
    bool isSendingNow() const { return sendingPacket != nullptr; }
    bool timerArmed() const { return enabled; }
    uint32_t timerDelay() const { return (uint32_t)interval; }
    void runTimer() { runOnce(); }

    // A frame that began at startMs, delivered when it ends
    void receive(uint32_t startMs, int16_t readState = RADIOLIB_ERR_NONE)
    {
        PacketHeader h = {};
        h.to = NODENUM_BROADCAST;
        h.from = 0x2002;
        h.id = 99;
        h.flags = 3 | (7 << PACKET_FLAGS_HOP_START_SHIFT);
        memset(phy.frame, 0x5A, sizeof(phy.frame));
        memcpy(phy.frame, &h, sizeof(h));
        phy.frameLen = sizeof(h) + PAYLOAD_LEN;
        phy.readState = readState;
        phy.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
        Time::setTestMillis(startMs + computeTimeOnAirMsec(phy.frameLen));
        notify(ISR_RX, true);
        runOnce();
    }
    void finishSending()
    {
        notify(ISR_TX, true);
        runOnce();
    }

    uint32_t getPacketTime(uint32_t len, bool) override { return computeTimeOnAirMsec(len); }
    int16_t getCurrentRSSI() override { return -120; }
    bool isChannelActive() override { return channelBusy; }
    bool isActivelyReceiving() override { return hearing; }
    void addReceiveMetadata(meshtastic_MeshPacket *) override
    {
        if (notifyDuringRx)
            notify(ISR_RX, false);
        notifyDuringRx = false;
    }
    bool wantsEarlyTxStage() const override { return stagesEarly; }
    void setRadioIsr(void (*)()) override {}
    void clearRadioIsr() override {}
};

class DiscardingRouter : public Router
{
  public:
    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override { packetPool.release(p); }
};

MockMeshService *mockMeshService;
Router *savedRouter;
AirTime *savedAirTime;
std::unique_ptr<TestRadio> radio;

// Queue a packet from ORIGIN until the delay drawn for it is at least minDelay. SNR 0 makes it a packet of our own.
uint32_t queuePacket(PacketId id, float snr, uint32_t minDelay = 0,
                     meshtastic_MeshPacket_Priority priority = meshtastic_MeshPacket_Priority_DEFAULT)
{
    for (int i = 0; i < 1000; i++) {
        meshtastic_MeshPacket *p = packetPool.allocZeroed();
        p->from = ORIGIN;
        p->to = NODENUM_BROADCAST;
        p->id = id;
        p->hop_limit = 3;
        p->hop_start = 7;
        p->priority = priority;
        p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
        p->encrypted.size = PAYLOAD_LEN;
        p->rx_snr = snr;
        p->rx_rssi = snr != 0 ? -100 : 0;
        TEST_ASSERT_EQUAL(ERRNO_OK, radio->send(p));
        if (radio->timerDelay() >= minDelay)
            return radio->timerDelay();
        radio->cancelSending(ORIGIN, id);
        radio->runTimer();
    }
    TEST_FAIL_MESSAGE("no long enough delay drawn");
    return 0;
}

void test_relay_resumesAfterReceivedFrame()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 5000);
    radio->receive(T0 + 2000);
    TEST_ASSERT_TRUE(radio->timerArmed());
    TEST_ASSERT_EQUAL_UINT32(delay - 2000, radio->timerDelay());
}

void test_relay_resumesAfterDamagedFrame()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 5000);
    radio->receive(T0 + 2000, RADIOLIB_ERR_CRC_MISMATCH);
    TEST_ASSERT_EQUAL_UINT32(delay - 2000, radio->timerDelay());
}

void test_relay_severalFramesTakeOffOnlyTheTimeBetweenThem()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 6000);
    radio->receive(T0 + 1000);
    radio->receive(Time::getMillis() + 700);
    TEST_ASSERT_EQUAL_UINT32(delay - 1700, radio->timerDelay());
    radio->receive(Time::getMillis() + 300);
    TEST_ASSERT_EQUAL_UINT32(delay - 2000, radio->timerDelay());
}

// The pending notification keeps the first frame from re-arming the timer, so the second has to account for both
void test_relay_frameHandledWithAnotherPendingIsNotTimeWaited()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 6000);
    radio->notifyDuringRx = true;
    radio->receive(T0 + 1000);
    radio->receive(Time::getMillis() + 700);
    TEST_ASSERT_EQUAL_UINT32(delay - 1700, radio->timerDelay());
}

void test_relay_queuedDuringAFrameKeepsItsWholeDelay()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 5000);
    radio->receive(T0 - 200);
    TEST_ASSERT_EQUAL_UINT32(delay, radio->timerDelay());
}

// The timer ends while the frame is still arriving, so the node looks again later, and then the frame completes
void test_relay_timerEndingDuringAFrameStillResumes()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 5000);
    Time::setTestMillis(T0 + delay);
    radio->hearing = true;
    radio->runTimer();
    TEST_ASSERT_FALSE(radio->isSendingNow());
    radio->hearing = false;
    radio->receive(T0 + delay - 400);
    TEST_ASSERT_EQUAL_UINT32(400, radio->timerDelay());
}

void test_relay_busyChannelScanStillResumes()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 5000);
    Time::setTestMillis(T0 + delay);
    radio->channelBusy = true;
    radio->runTimer();
    TEST_ASSERT_FALSE(radio->isSendingNow());
    radio->channelBusy = false;
    radio->receive(T0 + delay - 400);
    TEST_ASSERT_EQUAL_UINT32(400, radio->timerDelay());
}

void test_relay_withLessThanASlotLeftDrawsAgain()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 5000);
    radio->receive(T0 + delay - radio->slotMs() + 1);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32_MESSAGE(16 * radio->slotMs(), radio->timerDelay(), "a relay's window starts at slot 16");
}

void test_relay_signalThatNeverCompletesDoesNotBlockIt()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR);
    Time::setTestMillis(T0 + delay);
    radio->hearing = true;
    radio->runTimer();
    TEST_ASSERT_TRUE(radio->timerArmed());
    radio->hearing = false;
    Time::advanceTestMillis(radio->timerDelay());
    radio->runTimer();
    TEST_ASSERT_TRUE(radio->isSendingNow());
    radio->finishSending();
}

void test_relay_doesNotTakeOverAnotherPacketsDelay()
{
    queuePacket(1, STRONG_SNR, 5000);
    radio->cancelSending(ORIGIN, 1);
    queuePacket(2, WEAK_SNR);
    radio->receive(T0 + 100);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32_MESSAGE(24 * radio->slotMs(), radio->timerDelay(),
                                             "a weakly heard relay's window ends at slot 24");
}

// A radio that writes the payload early keeps its deadline apart from the timer
void test_stagedRelay_packetQueuedBehindDoesNotDelayIt()
{
    radio->stagesEarly = true;
    queuePacket(1, STRONG_SNR);
    radio->runTimer();
    Time::advanceTestMillis(radio->timerDelay() - 1);
    queuePacket(2, STRONG_SNR);
    Time::advanceTestMillis(1);
    radio->runTimer();
    TEST_ASSERT_TRUE(radio->isSendingNow());
    radio->finishSending();
}

// The frame that arrives while an own packet is first in the queue is not time the relay waited either
void test_relay_behindACancelledPacketStillResumes()
{
    const uint32_t delay = queuePacket(1, STRONG_SNR, 5000);
    Time::advanceTestMillis(100);
    queuePacket(2, 0, 0, meshtastic_MeshPacket_Priority_ACK);
    radio->receive(T0 + 200);
    const uint32_t frameMs = Time::getMillis() - (T0 + 200);
    radio->cancelSending(ORIGIN, 2);
    radio->receive(T0 + delay - 400);
    TEST_ASSERT_EQUAL_UINT32(400 + frameMs, radio->timerDelay());
}

void test_ownPacket_drawsAgain()
{
    int redrawn = 0;
    for (int i = 0; i < 30; i++) {
        Time::setTestMillis(T0);
        const uint32_t delay = queuePacket(1, 0, 3 * radio->slotMs());
        radio->receive(T0 + radio->slotMs());
        redrawn += radio->timerDelay() != delay - radio->slotMs();
        radio->cancelSending(ORIGIN, 1);
        radio->runTimer();
    }
    TEST_ASSERT_GREATER_THAN_MESSAGE(0, redrawn, "only relays resume their delay");
}

void test_lateWindowPacket_keepsItsDeadline()
{
    queuePacket(1, STRONG_SNR, 5000);
    radio->clampToLateRebroadcastWindow(ORIGIN, 1);
    const uint32_t deadline = T0 + radio->worstDelay(STRONG_SNR);
    radio->receive(T0 + 2000);
    TEST_ASSERT_EQUAL_UINT32(deadline - Time::getMillis(), radio->timerDelay());
}
} // namespace

void setUp(void)
{
    Time::setTestMillis(T0);
    radio.reset(new TestRadio());
}

void tearDown(void)
{
    radio->cancelSending(ORIGIN, 1);
    radio->cancelSending(ORIGIN, 2);
    radio.reset();
}

void setup()
{
    delay(10);
    initializeTestEnvironment();
    mockMeshService = new MockMeshService();
    service = mockMeshService;
    config.lora.tx_enabled = true;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    initRegion();
    savedRouter = router;
    savedAirTime = airTime;
    router = new DiscardingRouter();
    airTime = new AirTime();

    UNITY_BEGIN();
    RUN_TEST(test_relay_resumesAfterReceivedFrame);
    RUN_TEST(test_relay_resumesAfterDamagedFrame);
    RUN_TEST(test_relay_severalFramesTakeOffOnlyTheTimeBetweenThem);
    RUN_TEST(test_relay_frameHandledWithAnotherPendingIsNotTimeWaited);
    RUN_TEST(test_relay_queuedDuringAFrameKeepsItsWholeDelay);
    RUN_TEST(test_relay_timerEndingDuringAFrameStillResumes);
    RUN_TEST(test_relay_busyChannelScanStillResumes);
    RUN_TEST(test_relay_withLessThanASlotLeftDrawsAgain);
    RUN_TEST(test_relay_signalThatNeverCompletesDoesNotBlockIt);
    RUN_TEST(test_relay_doesNotTakeOverAnotherPacketsDelay);
    RUN_TEST(test_stagedRelay_packetQueuedBehindDoesNotDelayIt);
    RUN_TEST(test_relay_behindACancelledPacketStillResumes);
    RUN_TEST(test_ownPacket_drawsAgain);
    RUN_TEST(test_lateWindowPacket_keepsItsDeadline);
    delete router;
    router = savedRouter;
    delete airTime;
    airTime = savedAirTime;
    delete mockMeshService;
    service = nullptr;
    Time::useRealClock();
    exit(UNITY_END());
}

void loop() {}
