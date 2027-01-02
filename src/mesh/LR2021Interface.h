#pragma once
#if RADIOLIB_EXCLUDE_LR2021 != 1
#include "LR2021Patched.h"
#include "LR20x0Interface.h"
#include "RadioListenSet.h"

/**
 * Our adapter for LR2021 radios
 */
class LR2021Interface : public LR20x0Interface<LR2021Patched>
{
  public:
    LR2021Interface(LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                    RADIOLIB_PIN_TYPE busy);
    bool wideLora() override;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    bool init() override;
    bool reconfigure() override;
    bool recoverChipStateLoss() override;
    bool recoveryArmedReceive() const override;
    PathRef appliedPathForDetector(uint8_t detector) const override;
    bool readRxDetector(uint8_t &detector) const override;
    uint8_t receiveDetectors() const override { return LR2021_MAX_DETECTORS; }
    uint8_t armedReceivePaths(RadioPath *out, uint8_t maxCount) const override;
#ifdef PIO_UNIT_TESTING
    uint8_t appliedDetectorCountForTest() const { return appliedCount; }
    bool appliedValidForTest() const { return appliedValid; }
#endif

  protected:
    int16_t launchTransmit(size_t numbytes) override;

  private:
    PathRef desiredPaths[LR2021_MAX_DETECTORS] = {};
    PathRef appliedPaths[LR2021_MAX_DETECTORS] = {};
    uint8_t desiredCount = 0;
    uint8_t appliedCount = 0;
    uint32_t appliedGeneration = 0;
    bool desiredValid = false;
    bool appliedValid = false;
    bool recoveryArmed = false;

    int16_t clearSideDetectors();
    int16_t standbyAndClearSideDetectors();
    int16_t applySideDetectors(const ListenSetPlan &plan, bool &sideConfigCleared);
    void logListenSet(const ListenSetPlan &plan);
    void buildPublishedListenSet(ListenSetPlan &plan, PathRef *refs, uint8_t &publishedCount) const;
    void clearAppliedMap(bool updateReceiveMask = true);
    void setAppliedSingle(const PathRef &ref, bool armed, bool updateReceiveMask = true);
    void setAppliedPlan(const ListenSetPlan &plan, const PathRef *refs, bool armed, bool updateDesired);
#endif
};
#endif
