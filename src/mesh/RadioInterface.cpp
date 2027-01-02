#include "RadioInterface.h"
#include "Channels.h"
#include "DisplayFormatters.h"
#include "LLCC68Interface.h"
#include "LR1110Interface.h"
#include "LR1120Interface.h"
#include "LR1121Interface.h"
#include "LR2021Interface.h"
#include "MeshRadio.h"
#include "MeshService.h"
#include "MultiRadioInterface.h"
#include "NodeDB.h"
#include "RF95Interface.h"
#include "RadioPath.h"
#include "RadioPathService.h"
#include "Router.h"
#include "SX1262Interface.h"
#include "SX1268Interface.h"
#include "SX1280Interface.h"
#include "UptimeClock.h"
#include "configuration.h"
#include "detect/LoRaRadioType.h"
#include "main.h"
#include "meshUtils.h" // for pow_of_2
#include "sleep.h"
#include <algorithm>
#include <assert.h>
#include <cmath>
#include <pb_decode.h>
#include <pb_encode.h>
#include <string.h>

#ifdef ARCH_PORTDUINO
#include "platform/portduino/PortduinoGlue.h"
#include "platform/portduino/SimRadio.h"
#include "platform/portduino/TransparentRadio.h"
#include "platform/portduino/USBHal.h"
#endif

#if defined(ARCH_ESP32) && defined(USE_MCP23017)
#include "platform/esp32/MCP23017LockingArduinoHal.h"
#endif

#ifdef ARCH_STM32WL
#include "STM32WLE5JCInterface.h"
#endif

static const meshtastic_Config_LoRaConfig_ModemPreset PRESETS_STD[] = {
    PRESET(LONG_FAST),     PRESET(LONG_SLOW),   PRESET(MEDIUM_SLOW), PRESET(MEDIUM_FAST),  PRESET(SHORT_SLOW), PRESET(SHORT_FAST),
    PRESET(LONG_MODERATE), PRESET(SHORT_TURBO), PRESET(LONG_TURBO),  PRESET(MEDIUM_TURBO), MODEM_PRESET_END};

static const meshtastic_Config_LoRaConfig_ModemPreset PRESETS_EU_868[] = {
    PRESET(LONG_FAST),  PRESET(LONG_SLOW),  PRESET(MEDIUM_SLOW),   PRESET(MEDIUM_FAST),
    PRESET(SHORT_SLOW), PRESET(SHORT_FAST), PRESET(LONG_MODERATE), MODEM_PRESET_END};

static const meshtastic_Config_LoRaConfig_ModemPreset PRESETS_UNDEF[] = {PRESET(LONG_FAST), MODEM_PRESET_END};

static const meshtastic_Config_LoRaConfig_ModemPreset PRESETS_LITE[] = {PRESET(LITE_FAST), PRESET(LITE_SLOW), MODEM_PRESET_END};

static const meshtastic_Config_LoRaConfig_ModemPreset PRESETS_NARROW[] = {PRESET(NARROW_FAST), PRESET(NARROW_SLOW),
                                                                          MODEM_PRESET_END};

static const meshtastic_Config_LoRaConfig_ModemPreset PRESETS_TINY[] = {PRESET(TINY_FAST), PRESET(TINY_SLOW), MODEM_PRESET_END};

// The EU_868/EU_866/EU_N_868 trio share the 868 band but own mutually exclusive preset
// profiles. Selecting a preset locked to a sibling swaps the region to that sibling (see
// regionSwapForPreset), so from any region in the trio every one of these presets is
// selectable. This union is what we advertise to clients as the trio's legal list. It is a
// display-only superset: on-device enforcement still uses each region's own disjoint
// profile->presets, so this must never be assigned to a RegionProfile (that would make
// supportsPreset() accept the preset in place and defeat the swap). Keep in sync with the
// EU_868/EU_866/EU_N_868 profile lists below. Sized to the 11-preset wire cap.
static const meshtastic_Config_LoRaConfig_ModemPreset PRESETS_EU_SUPERSET[] = {
    PRESET(LONG_FAST),     PRESET(LONG_SLOW), PRESET(MEDIUM_SLOW), PRESET(MEDIUM_FAST), PRESET(SHORT_SLOW),  PRESET(SHORT_FAST),
    PRESET(LONG_MODERATE), PRESET(LITE_FAST), PRESET(LITE_SLOW),   PRESET(NARROW_FAST), PRESET(NARROW_SLOW), MODEM_PRESET_END};

// The EU_868/EU_866/EU_N_868 trio own mutually exclusive preset lists. Selecting a preset
// locked to a sibling means the user wants that sibling region, not the default preset.
static const meshtastic_Config_LoRaConfig_RegionCode SWAPPABLE_EU_REGIONS[] = {
    meshtastic_Config_LoRaConfig_RegionCode_EU_868,
    meshtastic_Config_LoRaConfig_RegionCode_EU_866,
    meshtastic_Config_LoRaConfig_RegionCode_EU_N_868,
};

static bool isSwappableEuRegion(meshtastic_Config_LoRaConfig_RegionCode code)
{
    for (auto c : SWAPPABLE_EU_REGIONS)
        if (c == code)
            return true;
    return false;
}

// Region profiles: bundle preset list + regulatory parameters shared across regions
// presets, spacing, padding, audio, licensed, text throttle, position throttle, telemetry throttle
const RegionProfile PROFILE_STD = {PRESETS_STD, 0, 0, true, false, 0, 1, 1};
const RegionProfile PROFILE_EU868 = {PRESETS_EU_868, 0, 0, false, false, 0, 1, 1};
const RegionProfile PROFILE_UNDEF = {PRESETS_UNDEF, 0, 0, true, false, 0, 1, 1};
const RegionProfile PROFILE_LITE = {PRESETS_LITE, 0.4, 0.0375f, false, false, 0, 10, 10};
const RegionProfile PROFILE_NARROW = {PRESETS_NARROW, 0, 0.0104f, true, false, 0, 1, 1};
// Ham '20kHz' profile. 15.6kHz bandwidth coerced to 20kHz via padding.
const RegionProfile PROFILE_HAM_20KHZ = {PRESETS_TINY, 0, 0.0022f, false, true, 0, 2, 2};
// Ham '100kHz' profile. 62.5kHz bandwidth coerced to 100kHz via padding.
const RegionProfile PROFILE_HAM_100KHZ = {PRESETS_NARROW, 0, 0.01875f, false, true, 0, 1, 1};

Observable<uint32_t> RadioInterface::loraRxPacketObservable;

#define RDEF(name, freq_start, freq_end, duty_cycle, power_limit, frequency_switching, wide_lora, profile_ptr, default_preset,   \
             override_slot)                                                                                                      \
    {meshtastic_Config_LoRaConfig_RegionCode_##name,                                                                             \
     freq_start,                                                                                                                 \
     freq_end,                                                                                                                   \
     duty_cycle,                                                                                                                 \
     power_limit,                                                                                                                \
     frequency_switching,                                                                                                        \
     wide_lora,                                                                                                                  \
     &profile_ptr,                                                                                                               \
     default_preset,                                                                                                             \
     override_slot,                                                                                                              \
     #name}

const RegionInfo regions[] = {
    /*
        https://link.springer.com/content/pdf/bbm%3A978-1-4842-4357-2%2F1.pdf
        https://www.thethingsnetwork.org/docs/lorawan/regional-parameters/
    */
    RDEF(US, 902.0f, 928.0f, 100, 30, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        EN300220 ETSI V3.2.1 [Table B.1, Item H, p. 21]

        https://www.etsi.org/deliver/etsi_en/300200_300299/30022002/03.02.01_60/en_30022002v030201p.pdf
        FIXME: https://github.com/meshtastic/firmware/issues/3371
     */
    RDEF(EU_433, 433.0f, 434.0f, 10, 10, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),
    /*
        https://www.thethingsnetwork.org/docs/lorawan/duty-cycle/
        https://www.thethingsnetwork.org/docs/lorawan/regional-parameters/
        https://www.legislation.gov.uk/uksi/1999/930/schedule/6/part/III/made/data.xht?view=snippet&wrap=true

        audio_permitted = false per regulation

        Special Note:
        The link above describes LoRaWAN's band plan, stating a power limit of 16 dBm. This is their own suggested specification,
        we do not need to follow it. The European Union regulations clearly state that the power limit for this frequency range is
        500 mW, or 27 dBm. It also states that we can use interference avoidance and spectrum access techniques (such as LBT +
        AFA) to avoid a duty cycle. (Please refer to line P page 22 of this document.)
        https://www.etsi.org/deliver/etsi_en/300200_300299/30022002/03.01.01_60/en_30022002v030101p.pdf

        EU 866MHz band (Band no. 46b of 2006/771/EC and subsequent amendments) for Non-specific short-range devices (SRD)
        Gives 4 channels at 865.7/866.3/866.9/867.5 MHz, 400 kHz gap plus 37.5 kHz padding between channels, 27 dBm,
        duty cycle 2.5% (mobile) or 10% (fixed) https://eur-lex.europa.eu/legal-content/EN/TXT/?uri=CELEX:02006D0771(01)-20250123

        EU 868MHz band: 3 channels at 869.410/869.4625/869.577 MHz
        Channel centres at 869.442/869.525/869.608 MHz,
        10.4 kHz padding on channels, 27 dBm, duty cycle 10%
    */
    RDEF(EU_868, 869.4f, 869.65f, 10, 27, false, false, PROFILE_EU868, PRESET(LONG_FAST), 0),
    RDEF(EU_866, 865.6f, 867.6f, 2.5, 27, false, false, PROFILE_LITE, PRESET(LITE_FAST), 0),
    RDEF(EU_N_868, 869.4f, 869.65f, 10, 27, false, false, PROFILE_NARROW, PRESET(NARROW_SLOW), 1),

    /*
        https://lora-alliance.org/wp-content/uploads/2020/11/lorawan_regional_parameters_v1.0.3reva_0.pdf
     */
    RDEF(CN, 470.0f, 510.0f, 100, 19, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        https://lora-alliance.org/wp-content/uploads/2020/11/lorawan_regional_parameters_v1.0.3reva_0.pdf
        https://www.arib.or.jp/english/html/overview/doc/5-STD-T108v1_5-E1.pdf
        https://qiita.com/ammo0613/items/d952154f1195b64dc29f
     */
    RDEF(JP, 920.5f, 923.5f, 100, 13, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        https://www.iot.org.au/wp/wp-content/uploads/2016/12/IoTSpectrumFactSheet.pdf
        https://iotalliance.org.nz/wp-content/uploads/sites/4/2019/05/IoT-Spectrum-in-NZ-Briefing-Paper.pdf
        Also used in Brazil.
     */
    RDEF(ANZ, 915.0f, 928.0f, 100, 30, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        433.05 - 434.79 MHz, 25mW EIRP max, No duty cycle restrictions
        AU Low Interference Potential https://www.acma.gov.au/licences/low-interference-potential-devices-lipd-class-licence
        NZ General User Radio Licence for Short Range Devices https://gazette.govt.nz/notice/id/2022-go3100
     */
    RDEF(ANZ_433, 433.05f, 434.79f, 100, 14, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        https://digital.gov.ru/uploaded/files/prilozhenie-12-k-reshenyu-gkrch-18-46-03-1.pdf

        Note:
            - We do LBT, so 100% is allowed.
     */
    RDEF(RU, 868.7f, 869.2f, 100, 20, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        https://www.law.go.kr/LSW/admRulLsInfoP.do?admRulId=53943&efYd=0
        https://resources.lora-alliance.org/technical-specifications/rp002-1-0-4-regional-parameters
     */
    RDEF(KR, 920.0f, 923.0f, 100, 23, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        Taiwan, 920-925Mhz, limited to 0.5W indoor or coastal, 1.0W outdoor.
        5.8.1 in the Low-power Radio-frequency Devices Technical Regulations
        https://www.ncc.gov.tw/english/files/23070/102_5190_230703_1_doc_C.PDF
        https://gazette.nat.gov.tw/egFront/e_detail.do?metaid=147283
     */
    RDEF(TW, 920.0f, 925.0f, 100, 27, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        https://lora-alliance.org/wp-content/uploads/2020/11/lorawan_regional_parameters_v1.0.3reva_0.pdf
     */
    RDEF(IN, 865.0f, 867.0f, 100, 30, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
         https://rrf.rsm.govt.nz/smart-web/smart/page/-smart/domain/licence/LicenceSummary.wdk?id=219752
         https://iotalliance.org.nz/wp-content/uploads/sites/4/2019/05/IoT-Spectrum-in-NZ-Briefing-Paper.pdf
      */
    RDEF(NZ_865, 864.0f, 868.0f, 100, 36, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
       https://lora-alliance.org/wp-content/uploads/2020/11/lorawan_regional_parameters_v1.0.3reva_0.pdf
       https://standard.nbtc.go.th/getattachment/Standards/%E0%B8%A1%E0%B8%B2%E0%B8%95%E0%B8%A3%E0%B8%90%E0%B8%B2%E0%B8%99%E0%B8%97%E0%B8%B2%E0%B8%87%E0%B9%80%E0%B8%97%E0%B8%84%E0%B8%99%E0%B8%B4%E0%B8%84%E0%B8%82%E0%B8%AD%E0%B8%87%E0%B9%80%E0%B8%84%E0%B8%A3%E0%B8%B7%E0%B9%88%E0%B8%AD%E0%B8%87%E0%B9%82%E0%B8%97%E0%B8%A3%E0%B8%84%E0%B8%A1%E0%B8%99%E0%B8%B2%E0%B8%84%E0%B8%A1/1033-2565.pdf.aspx?lang=th-TH
       Thailand 920-925 MHz set max TX power to 27 dBm and enforce 10% duty cycle, aligned with NBTC regulations.
    */
    RDEF(TH, 920.0f, 925.0f, 10, 27, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        433,05-434,7 Mhz 10 mW
        https://zakon.rada.gov.ua/laws/show/262-2026-п
    */
    RDEF(UA_433, 433.0f, 434.7f, 10, 10, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        Malaysia
        433 - 435 MHz at 100mW, no restrictions.
        https://www.mcmc.gov.my/skmmgovmy/media/General/pdf/Short-Range-Devices-Specification.pdf
    */
    RDEF(MY_433, 433.0f, 435.0f, 100, 20, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        Malaysia
        919 - 923 Mhz at 500mW, no restrictions.
        923 - 924 MHz at 500mW with 1% duty cycle OR frequency hopping.
        Frequency hopping is used for 919 - 923 MHz.
        https://www.mcmc.gov.my/skmmgovmy/media/General/pdf/Short-Range-Devices-Specification.pdf
    */
    RDEF(MY_919, 919.0f, 924.0f, 100, 27, true, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        Singapore
        SG_923 Band 30d: 917 - 925 MHz at 100mW, no restrictions.
        https://www.imda.gov.sg/-/media/imda/files/regulation-licensing-and-consultations/ict-standards/telecommunication-standards/radio-comms/imdatssrd.pdf
    */
    RDEF(SG_923, 917.0f, 925.0f, 100, 20, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        Philippines
                433 - 434.7 MHz <10 mW erp, NTC approved device required
                868 - 869.4 MHz <25 mW erp, NTC approved device required
                915 - 918 MHz <250 mW EIRP, no external antenna allowed
                https://github.com/meshtastic/firmware/issues/4948#issuecomment-2394926135
    */

    RDEF(PH_433, 433.0f, 434.7f, 100, 10, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),
    RDEF(PH_868, 868.0f, 869.4f, 100, 14, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),
    RDEF(PH_915, 915.0f, 918.0f, 100, 24, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        Kazakhstan
                433.075 - 434.775 MHz <10 mW EIRP, Low Powered Devices (LPD)
                863 - 868 MHz <25 mW EIRP, 500kHz channels allowed, must not be used at airfields
                                https://github.com/meshtastic/firmware/issues/7204
    */
    RDEF(KZ_433, 433.075f, 434.775f, 100, 10, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),
    RDEF(KZ_863, 863.0f, 868.0f, 100, 30, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        Nepal
        865 MHz to 868 MHz frequency band for IoT (Internet of Things), M2M (Machine-to-Machine), and smart metering use,
       specifically in non-cellular mode. https://www.nta.gov.np/uploads/contents/Radio-Frequency-Policy-2080-English.pdf
    */
    RDEF(NP_865, 865.0f, 868.0f, 100, 30, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        Brazil
        902 - 907.5 MHz , 1W power limit, no duty cycle restrictions
        https://github.com/meshtastic/firmware/issues/3741
    */
    RDEF(BR_902, 902.0f, 907.5f, 100, 30, false, false, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        ITU Region 1 (Europe, Africa, Middle East, former USSR) amateur 2m allocation: 144.000 - 146.000 MHz.
        Power limit is the regulatory ceiling (1 W / 30 dBm) - individual hardware will cap below this
        via its own PA curve; the field here is just the legal upper bound.

        Default slot: 26 (144.510 MHz)
        https://www.iaru-r1.org/wp-content/uploads/2020/12/VHF-Bandplan.pdf
    */
    RDEF(ITU1_2M, 144.0f, 146.0f, 100, 30, false, false, PROFILE_HAM_20KHZ, PRESET(TINY_FAST), 26),

    /*
        ITU Region 2 (Americas) amateur 2m allocation: 144.000 - 148.000 MHz.
        Typical admin rules (e.g. US FCC Part 97) allow well above 30 dBm for licensed operators.

        Default slot: 51 (145.010 MHz)
        https://www.arrl.org/band-plan
    */
    RDEF(ITU2_2M, 144.0f, 148.0f, 100, 30, false, false, PROFILE_HAM_20KHZ, PRESET(TINY_FAST), 51),

    /*
        ITU Region 3 (Asia/Pacific) amateur 2m allocation: 144.000 - 148.000 MHz.
        Typical admin rules allow well above 30 dBm for licensed operators.

        Default slot: 33 (144.650 MHz)
        https://www.iaru.org/wp-content/uploads/2020/01/R3-004-IARU-Region-3-Bandplan-rev.2.pdf
        https://www.wia.org.au/members/bandplans/data/documents/WIA%20Australian%20Band%20Plan%202026.pdf
    */
    RDEF(ITU3_2M, 144.0f, 148.0f, 100, 30, false, false, PROFILE_HAM_20KHZ, PRESET(TINY_FAST), 33),

    /*
        ITU Region 2 (Americas) amateur 1.25m '125cm' allocation: 220.000 - 225.000 MHz.
        Typical admin rules (e.g. US FCC Part 97) allow well above 30 dBm for licensed operators.
        Note: Some countries do not allocate 220-222 MHz (e.g. USA, Canada). Check local law!

        Default slot: 37 (223.650 MHz)
        https://www.arrl.org/band-plan
    */
    RDEF(ITU2_125CM, 220.0f, 225.0f, 100, 30, false, false, PROFILE_HAM_100KHZ, PRESET(NARROW_SLOW), 37),

    /*
        ITU Region 1 (Europe, Africa, Middle East, former USSR) amateur 70cm allocation: 430.000 - 440.000 MHz.
        Power limit is the regulatory ceiling (1 W / 30 dBm) - individual hardware will cap below this
        via its own PA curve; the field here is just the legal upper bound.

        Default slot: 37 (433.650 MHz)
    */
    RDEF(ITU1_70CM, 430.0f, 440.0f, 100, 30, false, false, PROFILE_HAM_100KHZ, PRESET(NARROW_SLOW), 37),

    /*
        ITU Region 2 (Americas) amateur 70cm allocation: 420.000 - 450.000 MHz.
        Typical admin rules (e.g. US FCC Part 97) allow well above 30 dBm for licensed operators.
        Note: Some countries do not allocate 420-430 MHz or 440-450 MHz. Check local law!

        Default slot: 137 (433.650 MHz)
    */
    RDEF(ITU2_70CM, 420.0f, 450.0f, 100, 30, false, false, PROFILE_HAM_100KHZ, PRESET(NARROW_SLOW), 137),

    /*
        ITU Region 3 (Asia/Pacific) amateur 70cm allocation: 430.000 - 450.000 MHz.
        Typical admin rules allow well above 30 dBm for licensed operators.
        Note: Some countries do not allocate 440-450 MHz. Check local law!

        Default slot: 37 (433.650 MHz)
    */
    RDEF(ITU3_70CM, 430.0f, 450.0f, 100, 30, false, false, PROFILE_HAM_100KHZ, PRESET(NARROW_SLOW), 37),

    /*
       2.4 GHZ WLAN Band equivalent. Only for SX128x chips.
    */
    RDEF(LORA_24, 2400.0f, 2483.5f, 100, 10, false, true, PROFILE_STD, PRESET(LONG_FAST), 0),

    /*
        This needs to be last. Same as US.
    */
    RDEF(UNSET, 902.0f, 928.0f, 100, 30, false, false, PROFILE_UNDEF, PRESET(LONG_FAST), 0),

};

const RegionInfo *myRegion;
bool RadioInterface::uses_default_frequency_slot = true;
bool RadioInterface::uses_custom_channel_name = false;

static uint8_t bytes[MAX_LORA_PAYLOAD_LEN + 1];

// Global LoRa radio type
LoRaRadioType radioType = NO_RADIO;

extern RadioLibHal *RadioLibHAL;
#if defined(HW_SPI1_DEVICE) && defined(ARCH_ESP32)
#if defined(HAS_SDCARD) && defined(SDCARD_USE_SPI1)
extern SPIClass &SPI1; // alias for SPI_HSPI; both on SPI2_HOST
#else
extern SPIClass SPI1;
#endif
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
bool shouldPrepareRadioPathsAfterDetection(bool correctionOk, bool pathsAlreadyRebuilt, bool rebootScheduled)
{
    return correctionOk && !pathsAlreadyRebuilt && !rebootScheduled;
}
#endif

#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static bool rebuildAndProgramRadioPaths(RadioInterface *rIf, RadioPathRebuildMode mode)
{
    if (!radioPathService.rebuildFromSettings(mode)) {
        LOG_ERROR("Radio path rebuild failed (%s)", mode == RadioPathRebuildMode::LeadOnly ? "lead path" : "listen set");
        return false;
    }
    if (!rIf->reconfigure()) {
        LOG_ERROR("Radio listen-set program failed");
        return false;
    }
    return true;
}

bool prepareRadioPathsAfterDetection(RadioInterface *rIf, bool pathsAlreadyRebuilt)
{
    if (pathsAlreadyRebuilt || !rIf || radioType != LR2021_RADIO)
        return true;
    if (rebuildAndProgramRadioPaths(rIf, RadioPathRebuildMode::Full))
        return true;
    LOG_ERROR("LR2021 automatic sideband setup failed; using lead path only");
    if (rebuildAndProgramRadioPaths(rIf, RadioPathRebuildMode::LeadOnly)) {
        LOG_ERROR("LR2021 radio listening on lead path only");
        return true;
    }
    LOG_ERROR("LR2021 lead-path listen setup failed");
    return false;
}

bool applyFreshSidebandChannelsAfterDetection()
{
    const bool fresh = channels.takeFreshDefaultsPending();
    if (!fresh || radioType != LR2021_RADIO)
        return false;
    AutoSidebandPreset presets[MAX_NUM_CHANNELS];
    const uint8_t count = radioPathService.automaticSidebandPresets(presets, MAX_NUM_CHANNELS);
    if (!channels.syncDefaultSidebandChannels(presets, count))
        return false;
    channels.onConfigChanged();
    return true; // saved by the caller, once the radio runs with them
}
#endif

[[maybe_unused]] static bool applyDiscoveredRegionCorrection(RadioInterface *rIf, bool identified, bool wideLora,
                                                             bool supportsSubGhz, bool rebootAfter, bool *pathsRebuilt = nullptr)
{
    if (pathsRebuilt)
        *pathsRebuilt = false;
    const RadioDiscoveryCorrection correction =
        radioDiscoveryRegionCorrection(config.lora.region, identified, wideLora, supportsSubGhz);
    if (!correction.applies)
        return true;
    LOG_WARN("Radio region unusable; correcting to %s", getRegion(correction.region)->name);
    const meshtastic_Config_LoRaConfig previousLora = config.lora;
    config.lora.region = correction.region;
    RadioInterface::clampConfigLora(config.lora);
    initRegion();
    bool rebuilt = radioPathService.rebuildFromSettings();
#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    bool leadOnly = false;
    if (!rebuilt && radioType == LR2021_RADIO) {
        LOG_ERROR("Region correction listen-set rebuild failed; retrying lead path only");
        rebuilt = radioPathService.rebuildFromSettings(RadioPathRebuildMode::LeadOnly);
        leadOnly = rebuilt;
    }
#endif
    if (!rebuilt) {
        LOG_ERROR("Region correction rebuild failed; keeping region");
        config.lora = previousLora;
        initRegion();
        return false;
    }
    if (nodeDB) {
        nodeDB->saveToDisk(SEGMENT_CONFIG);
        nodeDB->refreshCommittedLoraSlot();
#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
        nodeDB->noteCommittedLoraSettings();
#endif
    }
    if (rebootAfter) {
        if (pathsRebuilt)
            *pathsRebuilt = true;
        rebootAtMsec = Time::timerEndsAtMillis(5000);
        return true;
    }
    if (rIf && !rIf->reconfigure()) {
#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
        if (radioType == LR2021_RADIO && !leadOnly) {
            LOG_ERROR("Region correction listen-set program failed; retrying lead path only");
            if (rebuildAndProgramRadioPaths(rIf, RadioPathRebuildMode::LeadOnly)) {
                if (pathsRebuilt)
                    *pathsRebuilt = true;
                return true;
            }
        }
#endif
        LOG_WARN("Reconfigure failed, rebooting");
        if (screen) {
            screen->showSimpleBanner("Rebooting...");
        }
        rebootAtMsec = Time::timerEndsAtMillis(5000);
        return false;
    }
    if (pathsRebuilt)
        *pathsRebuilt = true;
    return true;
}

#if MESHTASTIC_MAX_RADIOS > 1 && defined(LORA1_CS)
/// Radio 1's drivers, in the order initLoRa() tries them on radio 0. The region doesn't matter here: a path decides.
static std::unique_ptr<RadioInterface> makeRadio1(uint8_t attempt)
{
    RadioLibInterface *const radio0 = RadioLibInterface::instance;
    LockingArduinoHal *const hal = static_cast<LockingArduinoHal *>(RadioLibHAL);
    if (!radio0 || !hal)
        return nullptr;
    // The last driver may have left these as outputs, and the next module may drive them itself
    for (uint32_t pin : {(uint32_t)LORA1_RXEN, (uint32_t)LORA1_TXEN})
        if (pin != RADIOLIB_NC)
            pinMode(pin, INPUT);

    std::unique_ptr<RadioLibInterface> radio;
    const char *name = "";
    uint8_t n = 0;
    RadioLibInterface::buildingRadio1 = true;
#if defined(USE_SX1262) && RADIOLIB_EXCLUDE_SX126X != 1
#ifdef SX126X_DIO3_TCXO_VOLTAGE
    if (attempt == n++) {
        auto sx = std::unique_ptr<SX1262Interface>(new SX1262Interface(hal, LORA1_CS, LORA1_IRQ, LORA1_RESET, LORA1_BUSY));
        sx->setTCXOVoltage(SX126X_DIO3_TCXO_VOLTAGE);
        radio = std::move(sx);
        name = "SX1262 with TCXO";
    }
#endif
    if (attempt == n++) {
        radio.reset(new SX1262Interface(hal, LORA1_CS, LORA1_IRQ, LORA1_RESET, LORA1_BUSY));
        name = "SX1262";
    }
#endif
#if defined(USE_SX1268) && RADIOLIB_EXCLUDE_SX126X != 1
#ifdef SX126X_DIO3_TCXO_VOLTAGE
    if (attempt == n++) {
        auto sx = std::unique_ptr<SX1268Interface>(new SX1268Interface(hal, LORA1_CS, LORA1_IRQ, LORA1_RESET, LORA1_BUSY));
        sx->setTCXOVoltage(SX126X_DIO3_TCXO_VOLTAGE);
        radio = std::move(sx);
        name = "SX1268 with TCXO";
    }
#endif
    if (attempt == n++) {
        radio.reset(new SX1268Interface(hal, LORA1_CS, LORA1_IRQ, LORA1_RESET, LORA1_BUSY));
        name = "SX1268";
    }
#endif
#if defined(USE_LLCC68) && RADIOLIB_EXCLUDE_SX126X != 1
    if (attempt == n++) {
        radio.reset(new LLCC68Interface(hal, LORA1_CS, LORA1_IRQ, LORA1_RESET, LORA1_BUSY));
        name = "LLCC68";
    }
#endif
#if defined(USE_LR1121) && RADIOLIB_EXCLUDE_LR11X0 != 1
    if (attempt == n++) {
        radio.reset(new LR1121Interface(hal, LORA1_CS, LORA1_IRQ, LORA1_RESET, LORA1_BUSY));
        name = "LR1121";
    }
#endif
#if defined(USE_LR2021) && RADIOLIB_EXCLUDE_LR2021 != 1
    if (attempt == n++) {
        radio.reset(new LR2021Interface(hal, LORA1_CS, LORA1_IRQ, LORA1_RESET, LORA1_BUSY));
        name = "LR2021";
    }
#endif
#if defined(USE_SX1280) && RADIOLIB_EXCLUDE_SX128X != 1
    if (attempt == n++) {
        radio.reset(new SX1280Interface(hal, LORA1_CS, LORA1_IRQ, LORA1_RESET, LORA1_BUSY));
        name = "SX1280";
    }
#endif
    RadioLibInterface::buildingRadio1 = false;
    if (!radio)
        return nullptr;
    LOG_INFO("Radio 1: try %s", name);
    // They only take turns while both are on one band. Cleared again if this driver is dropped.
    radio->setTransmitPeer(radio0, false);
    radio0->setTransmitPeer(radio.get(), false);
    return radio;
}
#endif

std::unique_ptr<RadioInterface> initLoRa()
{
    std::unique_ptr<RadioInterface> rIf = nullptr;

#if ARCH_PORTDUINO
    SPISettings loraSpiSettings(portduino_config.spiSpeed, MSBFIRST, SPI_MODE0);
#else
    SPISettings loraSpiSettings(4000000, MSBFIRST, SPI_MODE0);
#endif

#ifdef ARCH_PORTDUINO
    if (portduino_config.lora_module == use_transparent) {
#if HAS_TRANSPARENT_RADIO
        std::unique_ptr<TransparentLink> link = makeTransparentLink(portduino_config.lora_transparent_device);
        if (!link) {
            LOG_ERROR("Lora.TransparentDevice '%s' is neither a serial device path nor host[:port]",
                      portduino_config.lora_transparent_device.c_str());
            exit(EXIT_FAILURE);
        }
        rIf = std::unique_ptr<RadioInterface>(new TransparentRadio(std::move(link)));
        rIf->init(); // the link connects in the background and retries until the device answers
        return rIf;
#else
        LOG_ERROR("Lora.Module transparent is not supported on this platform");
        exit(EXIT_FAILURE);
#endif
    }

    // as one can't use a function pointer to the class constructor:
    auto loraModuleInterface = [](LockingArduinoHal *hal, RADIOLIB_PIN_TYPE cs, RADIOLIB_PIN_TYPE irq, RADIOLIB_PIN_TYPE rst,
                                  RADIOLIB_PIN_TYPE busy) {
        switch (portduino_config.lora_module) {
        case use_rf95:
            return std::unique_ptr<RadioInterface>(new RF95Interface(hal, cs, irq, rst, busy));
        case use_sx1262:
            return std::unique_ptr<RadioInterface>(new SX1262Interface(hal, cs, irq, rst, busy));
        case use_sx1268:
            return std::unique_ptr<RadioInterface>(new SX1268Interface(hal, cs, irq, rst, busy));
        case use_sx1280:
            return std::unique_ptr<RadioInterface>(new SX1280Interface(hal, cs, irq, rst, busy));
        case use_lr1110:
            return std::unique_ptr<RadioInterface>(new LR1110Interface(hal, cs, irq, rst, busy));
        case use_lr1120:
            return std::unique_ptr<RadioInterface>(new LR1120Interface(hal, cs, irq, rst, busy));
        case use_lr1121:
            return std::unique_ptr<RadioInterface>(new LR1121Interface(hal, cs, irq, rst, busy));
        case use_llcc68:
            return std::unique_ptr<RadioInterface>(new LLCC68Interface(hal, cs, irq, rst, busy));
        case use_lr2021:
            return std::unique_ptr<RadioInterface>(new LR2021Interface(hal, cs, irq, rst, busy));
        case use_simradio:
            return std::unique_ptr<RadioInterface>(new SimRadio);
        default:
            assert(0); // shouldn't happen
            return std::unique_ptr<RadioInterface>(nullptr);
        }
    };

    LOG_DEBUG("Activate %s radio on SPI port %s", portduino_config.loraModules[portduino_config.lora_module].c_str(),
              portduino_config.lora_spi_dev.c_str());
    if (portduino_config.lora_spi_dev == "ch341") {
        RadioLibHAL = ch341Hal.get(); // non-owning: the ch341 HAL stays owned by the global unique_ptr
        ch341Hal->setRadioPins(portduino_config.lora_cs_pin.pin, portduino_config.lora_busy_pin.pin);
    } else {
        if (RadioLibHAL != nullptr) {
            delete RadioLibHAL;
            RadioLibHAL = nullptr;
        }
        RadioLibHAL = new LockingArduinoHal(SPI, loraSpiSettings);
    }
    rIf =
        loraModuleInterface((LockingArduinoHal *)RadioLibHAL, portduino_config.lora_cs_pin.pin, portduino_config.lora_irq_pin.pin,
                            portduino_config.lora_reset_pin.pin, portduino_config.lora_busy_pin.pin);

    if (!rIf->init()) {
        LOG_WARN("No %s radio", portduino_config.loraModules[portduino_config.lora_module].c_str());
        if (rIf->regionCorrectionRequired()) {
            const RadioDiscoveryCorrection correction = radioDiscoveryRegionCorrection(config.lora.region, true, true, false);
            if (correction.applies) {
                if (!applyDiscoveredRegionCorrection(rIf.get(), true, true, false, true))
                    LOG_ERROR("Region correction rebuild failed");
                rIf = nullptr;
                return nullptr;
            }
        }
        rIf = nullptr;
        exit(EXIT_FAILURE);
    } else {
        LOG_INFO("%s init success", portduino_config.loraModules[portduino_config.lora_module].c_str());
    }

#elif defined(HW_SPI1_DEVICE)
    LockingArduinoHal *loraHal = new LockingArduinoHal(SPI1, loraSpiSettings);
    RadioLibHAL = loraHal;
#elif defined(ARCH_ESP32) && defined(USE_MCP23017)
    // Radio control lines (RESET/DIO1/BUSY) are virtual pins on an MCP23017 I2C expander
    LockingArduinoHal *loraHal = new MCP23017LockingArduinoHal(SPI, loraSpiSettings, mcpIoExpander);
    RadioLibHAL = loraHal;
#else // HW_SPI1_DEVICE
    LockingArduinoHal *loraHal = new LockingArduinoHal(SPI, loraSpiSettings);
    RadioLibHAL = loraHal;
#endif

// radio init MUST BE AFTER service.init, so we have our radio config settings (from nodedb init)
#if defined(USE_STM32WLx)
    if (!rIf) {
        rIf = std::unique_ptr<STM32WLE5JCInterface>(
            new STM32WLE5JCInterface(loraHal, SX126X_CS, SX126X_DIO1, SX126X_RESET, SX126X_BUSY));
        if (!rIf->init()) {
            LOG_WARN("No STM32WL radio");
            rIf = nullptr;
        } else {
            LOG_INFO("STM32WL init success");
            radioType = STM32WLx_RADIO;
        }
    }
#endif

#if defined(RF95_IRQ) && RADIOLIB_EXCLUDE_SX127X != 1
    if ((!rIf) && (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24)) {
        rIf = std::unique_ptr<RF95Interface>(new RF95Interface(loraHal, LORA_CS, RF95_IRQ, RF95_RESET, RF95_DIO1));
        if (!rIf->init()) {
            LOG_WARN("No RF95 radio");
            rIf = nullptr;
        } else {
            LOG_INFO("RF95 init success");
            radioType = RF95_RADIO;
        }
    }
#endif

#if defined(USE_SX1262) && !defined(ARCH_PORTDUINO) && !defined(TCXO_OPTIONAL) && RADIOLIB_EXCLUDE_SX126X != 1
    if ((!rIf) && (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24)) {
        auto sxIf =
            std::unique_ptr<SX1262Interface>(new SX1262Interface(loraHal, SX126X_CS, SX126X_DIO1, SX126X_RESET, SX126X_BUSY));
#ifdef SX126X_DIO3_TCXO_VOLTAGE
        sxIf->setTCXOVoltage(SX126X_DIO3_TCXO_VOLTAGE);
#endif
        if (!sxIf->init()) {
            LOG_WARN("No SX1262 radio");
#if (defined(USE_LR1121) || defined(USE_LR2021)) && defined(SX126X_RXEN) && (SX126X_RXEN != RADIOLIB_NC)
            // A begin() that succeeded before a later setup call failed leaves RXEN an output, and the
            // LR2021 module drives the same pin itself; on the LR1121 module it is the radio's IRQ
            pinMode(SX126X_RXEN, INPUT);
#endif
            rIf = nullptr;
        } else {
            LOG_INFO("SX1262 init success");
            rIf = std::move(sxIf);
            radioType = SX1262_RADIO;
        }
    }
#endif

#if defined(USE_SX1262) && !defined(ARCH_PORTDUINO) && defined(TCXO_OPTIONAL)
    if ((!rIf) && (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24)) {
        // try using the specified TCXO voltage
        auto sxIf =
            std::unique_ptr<SX1262Interface>(new SX1262Interface(loraHal, SX126X_CS, SX126X_DIO1, SX126X_RESET, SX126X_BUSY));
        sxIf->setTCXOVoltage(SX126X_DIO3_TCXO_VOLTAGE);
        if (!sxIf->init()) {
            LOG_WARN("No SX1262 radio with TCXO, Vref %fV", SX126X_DIO3_TCXO_VOLTAGE);
            rIf = nullptr;
        } else {
            LOG_INFO("SX1262 init success, %s, Vref %.1fV", sxIf->getTCXOVoltage() > 0 ? "TCXO" : "XTAL", sxIf->getTCXOVoltage());
            rIf = std::move(sxIf);
            radioType = SX1262_RADIO;
        }
    }

    if ((!rIf) && (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24)) {
        // If specified TCXO voltage fails, attempt to use DIO3 as a reference instead
        rIf = std::unique_ptr<SX1262Interface>(new SX1262Interface(loraHal, SX126X_CS, SX126X_DIO1, SX126X_RESET, SX126X_BUSY));
        if (!rIf->init()) {
            LOG_WARN("No SX1262 radio with XTAL, Vref 0.0V");
            rIf = nullptr;
        } else {
            LOG_INFO("SX1262 init success, XTAL, Vref 0.0V");
            radioType = SX1262_RADIO;
        }
    }
#endif

#if defined(USE_SX1268)
#if defined(SX126X_DIO3_TCXO_VOLTAGE) && defined(TCXO_OPTIONAL)
    if ((!rIf) && (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24)) {
        // try using the specified TCXO voltage
        auto sxIf =
            std::unique_ptr<SX1268Interface>(new SX1268Interface(loraHal, SX126X_CS, SX126X_DIO1, SX126X_RESET, SX126X_BUSY));
        sxIf->setTCXOVoltage(SX126X_DIO3_TCXO_VOLTAGE);
        if (!sxIf->init()) {
            LOG_WARN("No SX1268 radio with TCXO, Vref %fV", SX126X_DIO3_TCXO_VOLTAGE);
            rIf = nullptr;
        } else {
            LOG_INFO("SX1268 init success, %s, Vref %.1fV", sxIf->getTCXOVoltage() > 0 ? "TCXO" : "XTAL", sxIf->getTCXOVoltage());
            rIf = std::move(sxIf);
            radioType = SX1268_RADIO;
        }
    }
#endif
    if ((!rIf) && (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24)) {
        rIf = std::unique_ptr<SX1268Interface>(new SX1268Interface(loraHal, SX126X_CS, SX126X_DIO1, SX126X_RESET, SX126X_BUSY));
        if (!rIf->init()) {
            LOG_WARN("No SX1268 radio");
            rIf = nullptr;
        } else {
            LOG_INFO("SX1268 init success");
            radioType = SX1268_RADIO;
        }
    }
#endif

#if defined(USE_LLCC68)
    if ((!rIf) && (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24)) {
        rIf = std::unique_ptr<LLCC68Interface>(new LLCC68Interface(loraHal, SX126X_CS, SX126X_DIO1, SX126X_RESET, SX126X_BUSY));
        if (!rIf->init()) {
            LOG_WARN("No LLCC68 radio");
            rIf = nullptr;
        } else {
            LOG_INFO("LLCC68 init success");
            radioType = LLCC68_RADIO;
        }
    }
#endif

#if defined(USE_LR1110) && RADIOLIB_EXCLUDE_LR11X0 != 1
    if ((!rIf) && (config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_LORA_24)) {
        rIf = std::unique_ptr<LR1110Interface>(
            new LR1110Interface(loraHal, LR1110_SPI_NSS_PIN, LR1110_IRQ_PIN, LR1110_NRESET_PIN, LR1110_BUSY_PIN));
        if (!rIf->init()) {
            LOG_WARN("No LR1110 radio");
            rIf = nullptr;
        } else {
            LOG_INFO("LR1110 init success");
            radioType = LR1110_RADIO;
        }
    }
#endif

#if defined(USE_LR1120) && RADIOLIB_EXCLUDE_LR11X0 != 1
    if (!rIf) {
        rIf = std::unique_ptr<LR1120Interface>(
            new LR1120Interface(loraHal, LR1120_SPI_NSS_PIN, LR1120_IRQ_PIN, LR1120_NRESET_PIN, LR1120_BUSY_PIN));
        if (!rIf->init()) {
            LOG_WARN("No LR1120 radio");
            rIf = nullptr;
        } else {
            LOG_INFO("LR1120 init success");
            radioType = LR1120_RADIO;
        }
    }
#endif

#if defined(USE_LR1121) && RADIOLIB_EXCLUDE_LR11X0 != 1
    if (!rIf) {
        rIf = std::unique_ptr<LR1121Interface>(
            new LR1121Interface(loraHal, LR1121_SPI_NSS_PIN, LR1121_IRQ_PIN, LR1121_NRESET_PIN, LR1121_BUSY_PIN));
        if (!rIf->init()) {
            LOG_WARN("No LR1121 radio");
            rIf = nullptr;
        } else {
            LOG_INFO("LR1121 init success");
            radioType = LR1121_RADIO;
        }
    }
#endif

#if defined(USE_LR2021) && RADIOLIB_EXCLUDE_LR2021 != 1
    if (!rIf) {
        rIf = std::unique_ptr<LR2021Interface>(
            new LR2021Interface(loraHal, LR2021_SPI_NSS_PIN, LR2021_IRQ_PIN, LR2021_NRESET_PIN, LR2021_BUSY_PIN));
        if (!rIf->init()) {
            LOG_WARN("No LR2021 radio");
            rIf = nullptr;
        } else {
            LOG_INFO("LR2021 init success");
            radioType = LR2021_RADIO;
        }
    }
#endif

#if defined(USE_SX1280) && RADIOLIB_EXCLUDE_SX128X != 1
    if (!rIf) {
        rIf = std::unique_ptr<SX1280Interface>(new SX1280Interface(loraHal, SX128X_CS, SX128X_DIO1, SX128X_RESET, SX128X_BUSY));
        if (!rIf->init()) {
            const bool needsWideLora = rIf->regionCorrectionRequired();
            LOG_WARN("No SX1280 radio");
            if (needsWideLora && !applyDiscoveredRegionCorrection(rIf.get(), true, true, false, true))
                LOG_ERROR("Wide-LoRa region correction rebuild failed");
            rIf = nullptr;
        } else {
            LOG_INFO("SX1280 init success");
            radioType = SX1280_RADIO;
        }
    }
#endif

#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    bool freshSidebands = false;
    if (rIf && radioType == LR2021_RADIO)
        freshSidebands = applyFreshSidebandChannelsAfterDetection();
    else
        (void)channels.takeFreshDefaultsPending();
#endif
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    // check if the radio chip matches the selected region
    if ((config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_LORA_24) && rIf && (!rIf->wideLora())) {
        LOG_WARN("LoRa chip does not support 2.4GHz. Revert to unset");
        config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
        nodeDB->saveToDisk(SEGMENT_CONFIG);

        if (rIf && !rIf->reconfigure()) {
            LOG_WARN("Reconfigure failed, rebooting");
            if (screen) {
                screen->showSimpleBanner("Rebooting...");
            }
            rebootAtMsec = Time::timerEndsAtMillis(5000);
        }
    }
#else
    // check if the radio chip matches the selected region after successful identification
    bool pathsRebuilt = false;
    const bool correctionOk = applyDiscoveredRegionCorrection(rIf.get(), rIf != nullptr, rIf && rIf->wideLora(),
                                                              rIf && rIf->supportsSubGhz(), false, &pathsRebuilt);
    if (!correctionOk) {
        LOG_ERROR("Region correction failed; radio disabled, region unsaved");
        if (rIf)
            rIf->disable();
    }
#endif
#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    if (rIf && radioType == LR2021_RADIO &&
        shouldPrepareRadioPathsAfterDetection(correctionOk, pathsRebuilt, rebootAtMsec != 0)) {
        if (!prepareRadioPathsAfterDetection(rIf.get(), pathsRebuilt)) {
            LOG_ERROR("Radio path setup failed after detection; radio disabled");
            rIf->disable();
            freshSidebands = false;
        }
    }
    if (freshSidebands && correctionOk && nodeDB)
        nodeDB->saveToDisk(SEGMENT_CHANNELS);
#endif
#if MESHTASTIC_MAX_RADIOS > 1 && defined(LORA1_CS)
    if (rIf && !rIf->isDisabled()) {
        auto both = std::unique_ptr<MultiRadioInterface>(new MultiRadioInterface(std::move(rIf), makeRadio1));
        both->startOthers();
        return both;
    }
#endif
    return rIf;
}

void initRegion()
{
    const RegionInfo *r = regions;
#ifdef REGULATORY_LORA_REGIONCODE
    for (; r->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET && r->code != REGULATORY_LORA_REGIONCODE; r++)
        ;
    LOG_INFO("Wanted region %d, regulatory override to %s", config.lora.region, r->name);
#else
    for (; r->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET && r->code != config.lora.region; r++)
        ;
    LOG_INFO("Wanted region %d, using %s", config.lora.region, r->name);
#endif
    myRegion = r;
}

const RegionInfo *getRegion(meshtastic_Config_LoRaConfig_RegionCode code)
{
    const RegionInfo *r = regions;
    for (; r->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET && r->code != code; r++)
        ;
    return r;
}

bool isKnownModemPreset(meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    // Walks profile->presets directly rather than RegionInfo::supportsPreset(), which calls
    // back here for the UNSET entry. UNSET terminates the table, so it is checked last.
    for (const RegionInfo *r = regions;; r++) {
        for (size_t i = 0; r->profile->presets[i] != MODEM_PRESET_END; i++)
            if (r->profile->presets[i] == preset)
                return true;
        if (r->code == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
            return false;
    }
}

void getRegionPresetMap(meshtastic_LoRaRegionPresetMap &map)
{
    map = meshtastic_LoRaRegionPresetMap_init_zero;

    const size_t maxGroups = sizeof(map.groups) / sizeof(map.groups[0]);
    const size_t maxRegions = sizeof(map.region_groups) / sizeof(map.region_groups[0]);
    const size_t maxPresets = sizeof(map.groups[0].presets) / sizeof(map.groups[0].presets[0]);

    // Coalesce regions that share an identical preset list into one group. Two
    // regions belong to the same group when they share the same RegionProfile
    // (which owns the preset list + licensing) AND the same default preset.
    // Keyed by profile pointer, not the preset-array pointer: PROFILE_NARROW and
    // PROFILE_HAM_100KHZ share PRESETS_NARROW but differ in licensedOnly.
    const RegionProfile *groupProfile[sizeof(map.groups) / sizeof(map.groups[0])] = {};

    for (const RegionInfo *r = regions; r->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET; r++) {
        // No room left to map any further region; once full we can't add more, so
        // log once and stop. An incomplete map means clients won't constrain the
        // omitted regions, so this must be discoverable rather than silent.
        if (map.region_groups_count >= maxRegions) {
            LOG_ERROR("Region preset map full at %u regions; rest omitted", (unsigned)maxRegions);
            break;
        }

        // Find the group this region belongs to, or create it.
        int gi = -1;
        for (pb_size_t g = 0; g < map.groups_count; g++) {
            if (groupProfile[g] == r->profile && map.groups[g].default_preset == r->getDefaultPreset()) {
                gi = g;
                break;
            }
        }
        if (gi < 0) {
            if (map.groups_count >= maxGroups) {
                // Out of group slots (should not happen for the current table). The
                // region can't be advertised; skip it but make the gap visible.
                LOG_ERROR("Region preset map out of group slots (%u); region %d omitted", (unsigned)maxGroups, r->code);
                continue;
            }
            gi = map.groups_count++;
            groupProfile[gi] = r->profile;
            meshtastic_LoRaPresetGroup &grp = map.groups[gi];
            grp.default_preset = r->getDefaultPreset();
            grp.licensed_only = r->profile->licensedOnly;
            grp.presets_count = 0;
            // EU 86x siblings advertise the trio's superset - any of those presets is
            // reachable from here via an automatic region swap. Every other region
            // advertises exactly its own enforced profile list.
            const meshtastic_Config_LoRaConfig_ModemPreset *advertised =
                isSwappableEuRegion(r->code) ? PRESETS_EU_SUPERSET : r->profile->presets;
            for (size_t i = 0; advertised[i] != MODEM_PRESET_END && grp.presets_count < maxPresets; i++)
                grp.presets[grp.presets_count++] = advertised[i];
        }

        // Map this region to its group (capacity checked at the top of the loop).
        meshtastic_LoRaRegionPresets &rg = map.region_groups[map.region_groups_count++];
        rg.region = r->code;
        rg.group_index = (uint8_t)gi;
    }

#ifdef USERPREFS_LORACONFIG_MODEM_PRESET
    // A pinned preset is a statement of intent, not enforcement: supportsPreset() still accepts any
    // known preset while unset. Stock builds emit no UNSET entry, which clients read as unconstrained.
    if (map.groups_count < maxGroups && map.region_groups_count < maxRegions) {
        const RegionInfo *unset = getRegion(meshtastic_Config_LoRaConfig_RegionCode_UNSET);
        meshtastic_LoRaPresetGroup &grp = map.groups[map.groups_count];
        grp.presets_count = 1;
        grp.presets[0] = USERPREFS_LORACONFIG_MODEM_PRESET;
        grp.default_preset = USERPREFS_LORACONFIG_MODEM_PRESET;
        grp.licensed_only = unset->profile->licensedOnly;

        meshtastic_LoRaRegionPresets &rg = map.region_groups[map.region_groups_count++];
        rg.region = unset->code;
        rg.group_index = (uint8_t)map.groups_count++;
    } else {
        // Costs only the intent signal - clients fall back to unconstrained - but must not be silent.
        LOG_ERROR("Region preset map full; UNSET intent omitted");
    }
#endif
}

/**
 * Get duty cycle for current region. EU_866: 10% for routers, 2.5% for mobile.
 */
float getEffectiveDutyCycle(const RegionInfo *region)
{
    if (!region)
        return 100.0f;
    if (region->code == meshtastic_Config_LoRaConfig_RegionCode_EU_866) {
        if (config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER ||
            config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE) {
            return 10.0f;
        } else {
            return 2.5f;
        }
    }
    // For all other regions, return the standard duty cycle
    return region->dutyCycle;
}

float getEffectiveDutyCycle()
{
    // Conservative shared window: the strictest limit across the committed region and every active path.
    return std::min(getEffectiveDutyCycle(myRegion), radioPathService.activeDutyCycleLimit());
}

float getEffectiveDutyCycle(const RadioPath *path)
{
    float limit = getEffectiveDutyCycle();
    if (path) {
        const RegionInfo *region = getRegion(path->region);
        if (region && region->code == path->region)
            limit = std::min(limit, getEffectiveDutyCycle(region));
    }
    return limit;
}

uint32_t RadioInterface::getPacketTime(const meshtastic_MeshPacket *p, bool received)
{
    uint32_t pl = 0;
    if (p->which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
        pl = p->encrypted.size + sizeof(PacketHeader);
    } else {
        size_t numbytes = pb_encode_to_bytes(bytes, sizeof(bytes), &meshtastic_Data_msg, &p->decoded);
        pl = numbytes + sizeof(PacketHeader);
    }
    return getPacketTime(pl, received);
}

/**
 * Calculate airtime per
 * https://www.rs-online.com/designspark/rel-assets/ds-assets/uploads/knowledge-items/application-notes-for-the-internet-of-things/LoRa%20Design%20Guide.pdf
 * section 4
 */
uint32_t RadioInterface::computeTimeOnAirMsec(uint32_t pl) const
{
    float bandwidthHz = bw * 1000.0f;
    bool headDisable = false; // we currently always use the header
    float tSym = (1 << sf) / bandwidthHz;

    bool lowDataOptEn = radioPathLdroEnabled(sf, bw); // symbol time > 16 ms

    float tPreamble = (preambleLength + 4.25f) * tSym;
    // Semtech AN1200.13: whole 4-bit blocks first, then cr (the 4/cr denominator) coded symbols per block.
    float numPayloadSym =
        8 + std::max(ceilf((8.0f * pl - 4 * sf + 28 + 16 - 20 * headDisable) / (4 * (sf - 2 * lowDataOptEn))) * cr, 0.0f);
    float tPayload = numPayloadSym * tSym;
    float tPacket = tPreamble + tPayload;

    return tPacket * 1000;
}

/** The delay to use for retransmitting dropped packets */
uint32_t RadioInterface::getRetransmissionMsec(const meshtastic_MeshPacket *p)
{
    size_t numbytes = p->which_payload_variant == meshtastic_MeshPacket_decoded_tag
                          ? pb_encode_to_bytes(bytes, sizeof(bytes), &meshtastic_Data_msg, &p->decoded)
                          : p->encrypted.size + MESHTASTIC_HEADER_LENGTH;
    RadioPath attempt;
    bool haveAttempt = false;
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(p, ctx);
    if (lookup == PacketContextLookup::NotPool)
        LOG_ERROR("Retry timing: non-pool packet");
    else if (!radioPathService.singlePath() && lookup == PacketContextLookup::Present && ctx.path.valid() &&
             radioPathService.resolve(ctx.path, attempt))
        haveAttempt = true;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    if (!haveAttempt && !radioPathService.singlePath() && radioPathService.resolve(radioPathService.leadPath(), attempt))
        haveAttempt = true;
#endif
    uint32_t packetAirtime = haveAttempt ? radioPathTimeOnAirMsec(attempt, (uint32_t)(numbytes + sizeof(PacketHeader)))
                                         : getPacketTime((uint32_t)(numbytes + sizeof(PacketHeader)));
    uint32_t slotMs = haveAttempt ? slotTimeForPath(attempt) : slotTimeMsec;
    // Make sure enough time has elapsed for this packet to be sent and an ACK is received.
    float channelUtil = airTime->channelUtilizationPercent();
    uint8_t CWsize = map(channelUtil, 0, 100, CWmin, CWmax);
    // Assuming we pick max. of CWsize and there will be a client with SNR at half the range
    return 2 * packetAirtime + (pow_of_2(CWsize) + 2 * CWmax + pow_of_2(int((CWmax + CWmin) / 2))) * slotMs +
           PROCESSING_TIME_MSEC;
}

/** The delay to use when we want to send something */
uint32_t RadioInterface::getTxDelayMsec(const meshtastic_MeshPacket *p)
{
    return getTxDelayMsec(slotTimeForPacket(p));
}

uint32_t RadioInterface::getTxDelayMsec(uint32_t slotMsec)
{
    /** We wait a random multiple of 'slotTimes' (see definition in header file) in order to avoid collisions.
    The pool to take a random multiple from is the contention window (CW), which size depends on the
    current channel utilization. */
    float channelUtil = airTime->channelUtilizationPercent();
    uint8_t CWsize = map(channelUtil, 0, 100, CWmin, CWmax);
    // LOG_DEBUG("Current channel utilization is %f so setting CWsize to %d", channelUtil, CWsize);
    return random(0, pow_of_2(CWsize)) * slotMsec;
}

/** The CW size to use when calculating SNR_based delays */
uint8_t RadioInterface::getCWsize(float snr)
{
    // The minimum value for a LoRa SNR
    const int32_t SNR_MIN = -20;

    // The maximum value for a LoRa SNR
    const int32_t SNR_MAX = 10;

    return map(snr, SNR_MIN, SNR_MAX, CWmin, CWmax);
}

/** The worst-case SNR_based packet delay */
uint32_t RadioInterface::getTxDelayMsecWeightedWorst(float snr, const meshtastic_MeshPacket *p)
{
    return getTxDelayMsecWeightedWorst(snr, slotTimeForPacket(p));
}

uint32_t RadioInterface::getTxDelayMsecWeightedWorst(float snr, uint32_t slotMsec)
{
    uint8_t CWsize = getCWsize(snr);
    // offset the maximum delay for routers: (2 * CWmax * slotMsec)
    return (2 * CWmax * slotMsec) + pow_of_2(CWsize) * slotMsec;
}

/** Returns true if we should rebroadcast early like a ROUTER */
bool RadioInterface::shouldRebroadcastEarlyLikeRouter(meshtastic_MeshPacket *p)
{
    // If we are a ROUTER, we always rebroadcast early
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER) {
        return true;
    }

    // CLIENT_BASE always relays its favorites' packets, so relaying one heard directly early costs no extra airtime.
    // A favorite that hears only the base needs that relay as its implicit ACK before its retransmissions run out.
    // Ask the packet history, not the queued copy: our copy's hops no longer show how the packet reached us
    // (a favorite router's relay keeps its hop_limit, event mode caps hop_start).
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_CLIENT_BASE && nodeDB && router) {
        const meshtastic_NodeInfoLite *sender = nodeDB->getMeshNode(p->from);
        // Skip infrastructure roles favorited for Zero-Cost Hops so roof bases don't dogpile the router window.
        if (sender && nodeInfoLiteIsFavorite(sender) &&
            !IS_ONE_OF(sender->role, meshtastic_Config_DeviceConfig_Role_ROUTER, meshtastic_Config_DeviceConfig_Role_ROUTER_LATE,
                       meshtastic_Config_DeviceConfig_Role_CLIENT_BASE) &&
            router->wasHeardFromSender(p->id, p->from)) {
            return true;
        }
    }

    return false;
}

/** The delay to use when we want to flood a message */
uint32_t RadioInterface::getTxDelayMsecWeighted(meshtastic_MeshPacket *p)
{
    return getTxDelayMsecWeighted(p, slotTimeForPacket(p));
}

uint32_t RadioInterface::getTxDelayMsecWeighted(meshtastic_MeshPacket *p, uint32_t slotMsec)
{
    //  high SNR = large CW size (Long Delay)
    //  low SNR = small CW size (Short Delay)
    float snr = p->rx_snr;
    uint32_t delay = 0;
    uint8_t CWsize = getCWsize(snr);
    // LOG_DEBUG("rx_snr of %f so setting CWsize to:%d", snr, CWsize);
    if (shouldRebroadcastEarlyLikeRouter(p)) {
        delay = random(0, 2 * CWsize) * slotMsec;
        LOG_DEBUG_RADIO("rx_snr in packet. Router: tx delay:%d", delay);
    } else {
        // offset the maximum delay for routers: (2 * CWmax * slotMsec)
        delay = (2 * CWmax * slotMsec) + random(0, pow_of_2(CWsize)) * slotMsec;
        LOG_DEBUG_RADIO("rx_snr in packet. Tx delay:%d", delay);
    }

    return delay;
}

// Node IDs and packet IDs are formatted as 0x%08x in logs, and !%08x in user-facing display.
void printPacket(const char *prefix, const meshtastic_MeshPacket *p)
{
#if defined(DEBUG_PORT) && !defined(DEBUG_MUTE)
    std::string out =
        DEBUG_PORT.mt_sprintf("%s (id=0x%08x fr=0x%08x to=0x%08x, transport = %u, WantAck=%d, HopLim=%d Ch=%d", prefix, p->id,
                              p->from, p->to, p->transport_mechanism, p->want_ack, p->hop_limit, p->channel);
    if (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag) {
        auto &s = p->decoded;

        out += DEBUG_PORT.mt_sprintf(" Portnum=%d", s.portnum);

        if (s.want_response)
            out += DEBUG_PORT.mt_sprintf(" WANTRESP");

        if (p->pki_encrypted)
            out += DEBUG_PORT.mt_sprintf(" PKI");

        if (s.source != 0)
            out += DEBUG_PORT.mt_sprintf(" source=0x%08x", s.source);

        if (s.dest != 0)
            out += DEBUG_PORT.mt_sprintf(" dest=0x%08x", s.dest);

        if (s.request_id)
            out += DEBUG_PORT.mt_sprintf(" requestId=0x%08x", s.request_id);

        /* now inside Data and therefore kinda opaque
        if (s.which_ackVariant == SubPacket_success_id_tag)
            out += DEBUG_PORT.mt_sprintf(" successId=%08x", s.ackVariant.success_id);
        else if (s.which_ackVariant == SubPacket_fail_id_tag)
            out += DEBUG_PORT.mt_sprintf(" failId=%08x", s.ackVariant.fail_id); */
    } else {
        out += " encrypted";
        out += DEBUG_PORT.mt_sprintf(" len=%d", p->encrypted.size + sizeof(PacketHeader));
    }

    if (p->has_rx_time) // rx_time has explicit presence; a millis() placeholder isn't a real reading to print
        out += DEBUG_PORT.mt_sprintf(" rxtime=%u", p->rx_time);
    if (p->rx_snr != 0.0)
        out += DEBUG_PORT.mt_sprintf(" rxSNR=%g", p->rx_snr);
    if (p->has_rx_rssi) // rx_rssi has explicit presence; a != 0 check would hide a genuine 0 dBm reading
        out += DEBUG_PORT.mt_sprintf(" rxRSSI=%i", p->rx_rssi);
    if (p->via_mqtt != 0)
        out += DEBUG_PORT.mt_sprintf(" via MQTT");
    if (p->hop_start != 0)
        out += DEBUG_PORT.mt_sprintf(" hopStart=%d", p->hop_start);
    if (p->next_hop != 0)
        out += DEBUG_PORT.mt_sprintf(" nextHop=0x%x", p->next_hop);
    if (p->relay_node != 0)
        out += DEBUG_PORT.mt_sprintf(" relay=0x%x", p->relay_node);
    if (p->priority != 0)
        out += DEBUG_PORT.mt_sprintf(" priority=%d", p->priority);

    out += ")";
    LOG_DEBUG("%s", out.c_str());
#endif
}

RadioInterface *RadioInterface::active = nullptr;

RadioInterface::RadioInterface()
{
    assert(sizeof(PacketHeader) == MESHTASTIC_HEADER_LENGTH); // make sure the compiler did what we expected
    active = this;
}

// Radio pins the driver is never handed: the SPI bus and front-end pins firmware drives itself.
// int64_t fits -1 and RADIOLIB_NC; the trailing -1 keeps the array non-empty.
static const int64_t radioBusAndFrontEndPins[] = {
#ifdef LORA_SCK
    LORA_SCK,
#ifdef LORA_MISO
    LORA_MISO,
#endif
#ifdef LORA_MOSI
    LORA_MOSI,
#endif
#elif defined(PIN_SPI_SCK) && !defined(ARCH_STM32WL)
    // No LORA_SCK: the radio is on the core's default SPI bus (STM32WL's radio is internal)
    PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI,
#endif
#if defined(USE_LR1110) // gated like the radio factory: an unused chip's names may not expand
#ifdef LR1110_SPI_SCK_PIN
    LR1110_SPI_SCK_PIN,
#endif
#ifdef LR1110_SPI_MISO_PIN
    LR1110_SPI_MISO_PIN,
#endif
#ifdef LR1110_SPI_MOSI_PIN
    LR1110_SPI_MOSI_PIN,
#endif
#endif
#if defined(USE_LR1120)
#ifdef LR1120_SPI_SCK_PIN
    LR1120_SPI_SCK_PIN,
#endif
#ifdef LR1120_SPI_MISO_PIN
    LR1120_SPI_MISO_PIN,
#endif
#ifdef LR1120_SPI_MOSI_PIN
    LR1120_SPI_MOSI_PIN,
#endif
#endif
#if defined(USE_LR1121)
#ifdef LR1121_SPI_SCK_PIN
    LR1121_SPI_SCK_PIN,
#endif
#ifdef LR1121_SPI_MISO_PIN
    LR1121_SPI_MISO_PIN,
#endif
#ifdef LR1121_SPI_MOSI_PIN
    LR1121_SPI_MOSI_PIN,
#endif
#endif
#if defined(USE_LR2021)
#ifdef LR2021_SPI_SCK_PIN
    LR2021_SPI_SCK_PIN,
#endif
#ifdef LR2021_SPI_MISO_PIN
    LR2021_SPI_MISO_PIN,
#endif
#ifdef LR2021_SPI_MOSI_PIN
    LR2021_SPI_MOSI_PIN,
#endif
#ifdef LR2021_POWER_EN
    LR2021_POWER_EN,
#endif
#endif
#ifdef LORA_RXEN
    LORA_RXEN,
#endif
#ifdef LORA_TXEN
    LORA_TXEN,
#endif
#ifdef RF95_RXEN
    RF95_RXEN,
#endif
#ifdef RF95_TXEN
    RF95_TXEN,
#endif
#ifdef SX126X_POWER_EN
    SX126X_POWER_EN,
#endif
#ifdef SX126X_ANT_SW
    SX126X_ANT_SW,
#endif
#ifdef LORA_PA_POWER
    LORA_PA_POWER,
#endif
#ifdef LORA_KCT8103L_PA_CSD
    LORA_KCT8103L_PA_CSD,
#endif
#ifdef LORA_KCT8103L_PA_CTX
    LORA_KCT8103L_PA_CTX,
#endif
#ifdef LORA_GC1109_PA_EN
    LORA_GC1109_PA_EN,
#endif
#ifdef LORA_GC1109_PA_TX_EN
    LORA_GC1109_PA_TX_EN,
#endif
    -1};

bool isRadioPin(uint32_t pin)
{
    for (int64_t radioPin : radioBusAndFrontEndPins) {
        if (radioPin >= 0 && radioPin == (int64_t)pin)
            return true;
    }
    return RadioInterface::active && RadioInterface::active->usesPin(pin);
}

static meshtastic_Config_LoRaConfig_RegionCode regulatoryPinCode();

bool RadioInterface::reconfigure()
{
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    if (pathOverridePending) {
        pathOverridePending = false;
        applyPathSnapshot(pendingPath, pendingPathRef);
        return true;
    }
#endif
    return applyHomePath();
}

bool RadioInterface::applyHomePath()
{
#if MESHTASTIC_MAX_RADIOS > 1
    if (radioIndex != 0) {
        const PathRef home = radioPathService.homePath(radioIndex);
        RadioPath path;
        if (!radioPathService.resolve(home, path)) {
            LOG_ERROR("Radio %u has no path to listen on", (unsigned)radioIndex);
            return false;
        }
        applyPathSnapshot(path, home);
        LOG_INFO("Radio %u: path %u, %.3f MHz, %.1f kHz, SF%u, pwr %d", (unsigned)radioIndex, (unsigned)home.id,
                 (double)path.frequencyMHz, (double)path.bandwidthKHz, (unsigned)path.spreadFactor, (int)path.power);
        return true;
    }
#endif
    return applyModemConfig();
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
bool RadioInterface::reconfigureWithPath(const RadioPath &path, const PathRef &pathRef)
{
    const RadioPathIssue issue =
        validateRadioPathForHardware(path, devicestate.owner.is_licensed, wideLora(), supportsSubGhz(), regulatoryPinCode());
    if (issue != RadioPathIssue::None) {
        LOG_WARN("Reject RF path, issue %u", (unsigned)issue);
        return false;
    }
    pendingPath = path;
    pendingPathRef = pathRef;
    pathOverridePending = true;
    const bool ok = reconfigure();
    pathOverridePending = false;
    pendingPathRef = PathRef{};
    return ok;
}
#endif

bool RadioInterface::refreshAppliedPath()
{
    const PathRef ref = radioPathService.leadPath();
    RadioPath path;
    if (!radioPathService.resolve(ref, path))
        return false;
    applyPathSnapshot(path, ref);
    return true;
}

void RadioInterface::applyPathSnapshot(const RadioPath &path, const PathRef &pathRef)
{
    resolvedPath = path;
    appliedPath = pathRef;
    appliedDetector = 0;
    syncWord = path.syncWord;
    bw = path.bandwidthKHz;
    sf = path.spreadFactor;
    cr = path.codingRate;
    power = path.power;
    preambleLength = path.preambleLength;
    const uint32_t channel_num = path.slot == RADIO_PATH_SLOT_OVERRIDE ? (uint32_t)-1 : path.slot;
    saveChannelNum(channel_num);
    saveFreq(path.frequencyMHz);
    slotTimeMsec = computeSlotTimeMsec();
    preambleTimeMsec = preambleLength * (pow_of_2(sf) / bw);
}

bool RadioInterface::init()
{
    LOG_INFO("Start meshradio init");

    preflightSleepObserver.observe(&preflightSleep);
    notifyDeepSleepObserver.observe(&notifyDeepSleep);

    // we now expect interfaces to operate in promiscuous mode
    // radioIf.setThisAddress(nodeDB->getNodeNum()); // Note: we must do this here, because the nodenum isn't inited at
    // constructor time.

    return applyHomePath();
}

int RadioInterface::notifyDeepSleepCb(void *unused)
{
    sleep();
    return 0;
}

/**
 * Save our frequency for later reuse.
 */
void RadioInterface::saveFreq(float freq)
{
    savedFreq = freq;
}

/**
 * Save our frequency slot (aka channel) for later reuse.
 */
void RadioInterface::saveChannelNum(uint32_t channel_num)
{
    savedChannelNum = channel_num;
}

/**
 * Save our frequency for later reuse.
 */
float RadioInterface::getFreq()
{
    return savedFreq;
}

/**
 * Save our channel for later reuse.
 */
uint32_t RadioInterface::getChannelNum()
{
    return savedChannelNum;
}

/**
 * Send a client notification (error level unless specified). Safe to call when service is null (e.g. in tests).
 */
static void sendErrorNotification(const char *msg, meshtastic_ClientNotification_NotificationType type,
                                  meshtastic_LogRecord_Level level = meshtastic_LogRecord_Level_ERROR)
{
    if (!service)
        return;
    meshtastic_ClientNotification *cn = clientNotificationPool.allocZeroed();
    if (!cn)
        return;
    cn->level = level;
    cn->type = type;
    snprintf(cn->message, sizeof(cn->message), "%s", msg);
    service->sendClientNotification(cn);
}

/**
 * If currentRegion is one of the swappable EU regions and preset belongs to a sibling in
 * that trio, return the sibling region that owns the preset. Returns nullptr otherwise.
 */
const RegionInfo *RadioInterface::regionSwapForPreset(meshtastic_Config_LoRaConfig_RegionCode currentRegion,
                                                      meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    return radioPathRegionSwapForPreset(currentRegion, preset);
}

/**
 * Checks if a region is valid for the current settings, with no side effects.
 * Safe to call speculatively (e.g. from UI pickers). When errBuf/errType are given,
 * they receive the human-readable failure reason and its notification type.
 * Returns false if not compatible.
 */
bool RadioInterface::checkConfigRegion(const meshtastic_Config_LoRaConfig &loraConfig, char *errBuf, size_t errLen,
                                       bool prospectiveLicensedOwner, meshtastic_ClientNotification_NotificationType *errType)
{
    const RegionInfo *newRegion = getRegion(loraConfig.region);

    // Reject unrecognized region codes (getRegion returns UNSET sentinel for unknown codes)
    if (newRegion->code != loraConfig.region) {
        if (errBuf)
            snprintf(errBuf, errLen, "Region code %d is not recognized", loraConfig.region);
        if (errType)
            *errType = meshtastic_ClientNotification_NotificationType_LORA_REGION_UNRECOGNIZED;
        return false;
    }

    // If you are not licensed, you can't use ham regions.
    if (newRegion->profile->licensedOnly && !devicestate.owner.is_licensed && !prospectiveLicensedOwner) {
        if (errBuf)
            snprintf(errBuf, errLen, "Region %s requires licensed mode", newRegion->name);
        if (errType)
            *errType = meshtastic_ClientNotification_NotificationType_LORA_REGION_REQUIRES_LICENSE;
        return false;
    }

    // Hardware compatibility: wide-LoRa (2.4 GHz) regions need a wide-capable radio, and
    // sub-GHz regions need a radio that can tune below 2.4 GHz (SX128x cannot). UNSET is
    // always allowed since it is the "no region" state.
    if (newRegion->code != meshtastic_Config_LoRaConfig_RegionCode_UNSET && RadioLibInterface::instance) {
        const char *unsupported = nullptr;
        if (newRegion->wideLora && !RadioLibInterface::instance->wideLora()) {
            unsupported = "2.4 GHz";
        } else if (!newRegion->wideLora && !RadioLibInterface::instance->supportsSubGhz()) {
            unsupported = "sub-GHz";
        }
        if (unsupported) {
            if (errBuf)
                snprintf(errBuf, errLen, "Region %s needs %s, which this radio does not support", newRegion->name, unsupported);
            if (errType)
                *errType = meshtastic_ClientNotification_NotificationType_LORA_REGION_UNSUPPORTED_BY_RADIO;
            return false;
        }
    }

    return true;
}

/**
 * Checks if a region is valid for the current settings. On failure, logs at ERROR,
 * records a critical error, and sends a client notification.
 * Returns false if not compatible.
 */
bool RadioInterface::validateConfigRegion(const meshtastic_Config_LoRaConfig &loraConfig)
{
    char err_string[160];
    meshtastic_ClientNotification_NotificationType errType = meshtastic_ClientNotification_NotificationType_UNSET;
    if (checkConfigRegion(loraConfig, err_string, sizeof(err_string), false, &errType))
        return true;

    LOG_ERROR("%s", err_string);
    RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
    sendErrorNotification(err_string, errType);
    return false;
}

static meshtastic_Config_LoRaConfig_RegionCode regulatoryPinCode()
{
#ifdef REGULATORY_LORA_REGIONCODE
    return REGULATORY_LORA_REGIONCODE;
#else
    return meshtastic_Config_LoRaConfig_RegionCode_UNSET;
#endif
}

#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
static RadioPathResolveOptions radioPathResolveOptions()
{
    RadioPathResolveOptions options;
    options.licensed = devicestate.owner.is_licensed;
    options.regulatoryPin = regulatoryPinCode();
    return options;
}

static const char *rawPrimaryChannelName()
{
    return channels.getNumChannels() ? channels.getByIndex(channels.getPrimaryIndex()).settings.name : "";
}

static void reportRadioPathIssues(const RadioPathResolution &res)
{
    char err_string[160];
    for (uint8_t i = 0; i < res.issueCount; i++) {
        const RadioPathIssueRecord &rec = res.issues[i];
        const RegionInfo *region = getRegion(rec.region);
        const char *presetName = DisplayFormatters::getModemPresetDisplayName(rec.preset, false, true);
        switch (rec.code) {
        case RadioPathIssue::PresetRegionSwap: {
            const RegionInfo *swapRegion = getRegion(rec.swapRegion);
            snprintf(err_string, sizeof(err_string), "Preset %s swaps region %s to %s", presetName, region->name,
                     swapRegion->name);
#if RADIO_DEBUG
            LOG_INFO("%s", err_string);
#endif
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_PRESET_REGION_SWAP,
                                  meshtastic_LogRecord_Level_INFO);
            break;
        }
        case RadioPathIssue::PresetInvalidForRegion: {
            const char *defaultName = DisplayFormatters::getModemPresetDisplayName(region->getDefaultPreset(), false, true);
            snprintf(err_string, sizeof(err_string), "Preset %s invalid for %s, using %s", presetName, region->name, defaultName);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_PRESET_INVALID_FOR_REGION);
            break;
        }
        case RadioPathIssue::BandwidthExceedsRegion:
            snprintf(err_string, sizeof(err_string), "%s span %.0fkHz < requested %.0fkHz", region->name, rec.spanKHz,
                     rec.bandwidthKHz);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_BANDWIDTH_EXCEEDS_REGION);
            break;
        case RadioPathIssue::ChannelNumberInvalid:
            snprintf(err_string, sizeof(err_string), "Channel number %u invalid for %s, max is %u", rec.slot, region->name,
                     rec.maxSlots);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_CHANNEL_NUM_INVALID);
            break;
        case RadioPathIssue::RegionUnrecognized:
            snprintf(err_string, sizeof(err_string), "Region code %d is not recognized", rec.region);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_REGION_UNRECOGNIZED);
            break;
        case RadioPathIssue::RegionRequiresLicense:
            snprintf(err_string, sizeof(err_string), "Region %s requires licensed mode", region->name);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_REGION_REQUIRES_LICENSE);
            break;
        case RadioPathIssue::RadioUnsupported:
            snprintf(err_string, sizeof(err_string), "Region %s is not supported by this radio", region->name);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_REGION_UNSUPPORTED_BY_RADIO);
            break;
        case RadioPathIssue::OverrideFrequencyOutOfBand:
            snprintf(err_string, sizeof(err_string), "Override frequency is outside the %s band", region->name);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_CHANNEL_NUM_INVALID);
            break;
        case RadioPathIssue::InvalidModulation:
            snprintf(err_string, sizeof(err_string), "Invalid modulation parameters for %s", region->name);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_PRESET_INVALID_FOR_REGION);
            break;
        default:
            break;
        }
    }
}
#endif

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
// One path: check the settings in place, without building a resolution with its list of issues
bool RadioInterface::checkOrClampConfigLora(meshtastic_Config_LoRaConfig &loraConfig, bool clamp)
{
    char err_string[160];
    float check_bw;

    const RegionInfo *newRegion = getRegion(loraConfig.region);

    const char *presetName = DisplayFormatters::getModemPresetDisplayName(loraConfig.modem_preset, false, loraConfig.use_preset);

    // Check preset validity (only when use_preset is true)
    if (loraConfig.use_preset) {
        check_bw = modemPresetToBwKHz(loraConfig.modem_preset, newRegion->wideLora);

        bool preset_valid = newRegion->supportsPreset(loraConfig.modem_preset);
        if (!preset_valid) {
            // A preset locked to a sibling of the swappable EU regions swaps the region instead
            // of clamping the preset, as long as the previous region was itself one of the trio.
            const RegionInfo *swapRegion = regionSwapForPreset(loraConfig.region, loraConfig.modem_preset);
            if (swapRegion) {
                if (!clamp) {
                    // Validation must still fail so callers route into the clamp, but quietly:
                    // the clamp will accept this config by swapping regions, so don't record a
                    // critical error or alarm the user over a change that is about to succeed.
                    LOG_INFO("Preset %s implies region swap %s to %s, defer to clamp", presetName, newRegion->name,
                             swapRegion->name);
                    return false;
                }
                snprintf(err_string, sizeof(err_string), "Preset %s swaps region %s to %s", presetName, newRegion->name,
                         swapRegion->name);
                LOG_INFO("%s", err_string);
                sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_PRESET_REGION_SWAP,
                                      meshtastic_LogRecord_Level_INFO);

                loraConfig.region = swapRegion->code;
                newRegion = swapRegion;
                check_bw = modemPresetToBwKHz(loraConfig.modem_preset, newRegion->wideLora);
                preset_valid = true;
            }
        }
        if (!preset_valid) {
            const char *defaultName = DisplayFormatters::getModemPresetDisplayName(newRegion->getDefaultPreset(), false, true);
            if (clamp) {
                snprintf(err_string, sizeof(err_string), "Preset %s invalid for %s, using %s", presetName, newRegion->name,
                         defaultName);
            } else {
                snprintf(err_string, sizeof(err_string), "Preset %s invalid for %s", presetName, newRegion->name);
            }
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_PRESET_INVALID_FOR_REGION);

            if (clamp) {
                loraConfig.modem_preset = newRegion->getDefaultPreset();
                check_bw = modemPresetToBwKHz(loraConfig.modem_preset, newRegion->wideLora);
            } else {
                return false;
            }
        }
    } else {
        // Clamp at the source so numFreqSlots below can never be 0 (bandwidth 0 is reachable from a crafted set_config)
        check_bw = clampBandwidthKHz(bwCodeToKHz(loraConfig.bandwidth));
    }

    // Calculate width of slots (aka channels) based on bandwidth and any spacing or padding required by the region:
    // spacing = gap between slots (0 for continuous spectrum) and at the beginning of the band
    // padding = gap at the beginning and end of the slots (0 for no padding)
    const float freqSlotWidth = newRegion->profile->spacing + (newRegion->profile->padding * 2) + (check_bw / 1000); // in MHz

    // Check if the region supports the requested bandwidth
    if ((newRegion->freqEnd - newRegion->freqStart) < freqSlotWidth) {
        const float regionSpanKHz = (newRegion->freqEnd - newRegion->freqStart) * 1000.0f;
        snprintf(err_string, sizeof(err_string), "%s span %.0fkHz < requested %.0fkHz", newRegion->name, regionSpanKHz, check_bw);
        LOG_ERROR("%s", err_string);
        RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
        sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_BANDWIDTH_EXCEEDS_REGION);

        if (clamp) {
            loraConfig.bandwidth = bwKHzToCode(modemPresetToBwKHz(newRegion->getDefaultPreset(), newRegion->wideLora));
        } else {
            return false;
        }
    }

    // Without a usable channel file the boot clamp runs before initDefaults() fills the table: resolve a blank primary.
    const char *channelName =
        channels.getNumChannels()
            ? channels.getName(channels.getPrimaryIndex())
            : DisplayFormatters::getModemPresetDisplayName(config.lora.modem_preset, false, config.lora.use_preset);
    const char *presetNameDisplay =
        DisplayFormatters::getModemPresetDisplayName(loraConfig.modem_preset, false, loraConfig.use_preset);
    // After any clamp above, so this is the count applyModemConfig() tunes against
    const uint32_t numFreqSlots = frequencySlotCount(loraConfig);

    if (loraConfig.override_frequency == 0) {
        // Unpinned, or pinned to the slot the region rule derives anyway
        meshtastic_Config_LoRaConfig unpinned = loraConfig;
        unpinned.channel_num = 0;
        uses_default_frequency_slot =
            (loraConfig.channel_num == 0) || (loraConfig.channel_num == resolveFrequencySlot(unpinned, channelName));

        // check if user setting different to preset name
        uses_custom_channel_name = (strcmp(channelName, presetNameDisplay) != 0);

        if (loraConfig.channel_num > numFreqSlots) {
            snprintf(err_string, sizeof(err_string), "Channel number %u invalid for %s, max is %u", loraConfig.channel_num,
                     newRegion->name, numFreqSlots);
            LOG_ERROR("%s", err_string);
            RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_INVALID_RADIO_SETTING);
            sendErrorNotification(err_string, meshtastic_ClientNotification_NotificationType_LORA_CHANNEL_NUM_INVALID);

            if (!clamp)
                return false;
            // The pin is what failed: clear it so the region rule picks the slot, and keeps following the channel name
            loraConfig.channel_num = 0;
            uses_default_frequency_slot = true;
        } // end of channel number check
    } else {
        // if we have a frequency override, we ignore the channel number and just use the override frequency
        snprintf(err_string, sizeof(err_string), "Frequency override in place, using %.3f", loraConfig.override_frequency);
    }
    return true;
}

bool RadioInterface::validateConfigLora(const meshtastic_Config_LoRaConfig &loraConfig)
{
    auto copy = loraConfig;
    return checkOrClampConfigLora(copy, false);
}
#else
/** Internal helper: validate or clamp a LoRa config against its region; clamp emits diagnostics. */
bool RadioInterface::checkOrClampConfigLora(meshtastic_Config_LoRaConfig &loraConfig, bool clamp)
{
    RadioPathResolution res;
    const bool ok = resolveRadioPath(loraConfig, rawPrimaryChannelName(), radioPathResolveOptions(), clamp, res);
    if (!clamp)
        return ok;
    reportRadioPathIssues(res);
    if (!ok)
        return false;
    loraConfig = res.canonical;
    uses_default_frequency_slot = res.usesDefaultFrequencySlot;
    uses_custom_channel_name = res.customChannelName;
    return true;
}

bool RadioInterface::validateConfigLora(const meshtastic_Config_LoRaConfig &loraConfig)
{
    RadioPathResolution res;
    return resolveRadioPath(loraConfig, "", radioPathResolveOptions(), false, res);
}
#endif

void RadioInterface::clampConfigLora(meshtastic_Config_LoRaConfig &loraConfig)
{
    checkOrClampConfigLora(loraConfig, true);
}

uint32_t RadioInterface::frequencySlotCount(const meshtastic_Config_LoRaConfig &loraConfig)
{
    return radioPathFrequencySlotCount(loraConfig, radioPathEffectiveRegion(loraConfig, regulatoryPinCode()));
}

uint32_t RadioInterface::resolveFrequencySlot(const meshtastic_Config_LoRaConfig &loraConfig, const char *channelName)
{
    return radioPathResolveFrequencySlot(loraConfig, channelName, radioPathEffectiveRegion(loraConfig, regulatoryPinCode()));
}

/**
 * Pull our channel settings etc... from protobufs to the dumb interface settings
 * Note: this must be given only settings which have been validated or clamped!
 */
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
bool RadioInterface::applyModemConfig()
{
    // Set up default configuration
    // No Sync Words in LORA mode
    meshtastic_Config_LoRaConfig &loraConfig = config.lora;
    const RegionInfo *newRegion = getRegion(loraConfig.region);
    myRegion = newRegion;

    if (loraConfig.use_preset) {
        if (!validateConfigLora(loraConfig)) {
            // A failed pin alone must not cost a valid preset; the clamp can also swap EU sibling regions
            clampConfigLora(loraConfig);
            newRegion = myRegion = getRegion(loraConfig.region);
        }
        uint8_t newcr;
        modemPresetToParams(loraConfig.modem_preset, newRegion->wideLora, bw, sf, newcr);
        // If custom CR is being used already, check if the new preset is higher
        if (loraConfig.coding_rate >= 5 && loraConfig.coding_rate <= 8 && loraConfig.coding_rate < newcr) {
            cr = newcr;
            LOG_INFO("Default Coding Rate above custom setting, use %u", cr);
        }
        // If the custom CR is higher than the preset, use it
        else if (loraConfig.coding_rate >= 5 && loraConfig.coding_rate <= 8 && loraConfig.coding_rate > newcr) {
            cr = loraConfig.coding_rate;
            LOG_INFO("Using custom Coding Rate %u", cr);
        } else {
            cr = newcr;
        }

    } else { // if not using preset, then just use the custom settings
        if (validateConfigLora(loraConfig)) {
        } else {
            LOG_WARN("Invalid LoRa config, can't apply modem config - fall back to %s defaults", newRegion->name);
            clampConfigLora(loraConfig);
        }
        // Clamp at the source so numFreqSlots below can never be 0 (a bandwidth-0 config may already be persisted)
        bw = clampBandwidthKHz(bwCodeToKHz(loraConfig.bandwidth));
        sf = loraConfig.spread_factor;
        cr = loraConfig.coding_rate;
    }

    power = loraConfig.tx_power;

    if ((power == 0) || ((power > newRegion->powerLimit) && !devicestate.owner.is_licensed))
        power = newRegion->powerLimit;

    if (power == 0)
        power = 17; // Default to this power level if we don't have a valid regional power limit (powerLimit of newRegion defaults
                    // to 0, currently no region has an actual power limit of 0 [dBm] so we can assume regions which have this
                    // variable set to 0 don't have a valid power limit)

    // Set final tx_power back onto config
    loraConfig.tx_power = (int8_t)power; // cppcheck-suppress assignmentAddressToInteger

    uint32_t channel_num;
    float freq;

    // Calculate number of frequency slots (aka Channels):
    // spacing = gap between channels (0 for continuous spectrum) and at the beginning of the band
    // padding = gap at the beginning and end of the channel (0 for no padding)
    float freqSlotWidth = newRegion->profile->spacing + (newRegion->profile->padding * 2) + (bw / 1000); // in MHz
    uint32_t numFreqSlots = round((newRegion->freqEnd - newRegion->freqStart + newRegion->profile->spacing) / freqSlotWidth);
    const char *channelName = channels.getName(channels.getPrimaryIndex());

    // override if we have a verbatim frequency
    if (loraConfig.override_frequency) {
        freq = loraConfig.override_frequency;
        channel_num = -1;
        uses_default_frequency_slot = false;
    } else {
        // The same resolver the beacon advertises with; channel_num here is zero-based (aka frequency slot)
        channel_num = resolveFrequencySlot(loraConfig, channelName) - 1;

        // Calculate frequency: freqStart is band edge, add half bandwidth (plus optional padding) to get middle of first channel
        // subsequent channels are spaced by freqSlotWidth
        freq = newRegion->freqStart + (bw / 2000) + newRegion->profile->padding + (channel_num * freqSlotWidth); // in MHz
    }

    saveChannelNum(channel_num);
    saveFreq(freq + loraConfig.frequency_offset);

    if (newRegion->wideLora) {                          // clamp if wide freq range
        preambleLength = wideLoraPreambleLengthDefault; // 12 is the default for operation above 2GHz
    } else {
        preambleLength =
            preambleLengthDefault; // 8 is default, but we use longer to increase the amount of sleep time when receiving
    }

    // What the drivers read, for the one path there is
    resolvedPath.region = newRegion->code;
    resolvedPath.preset = loraConfig.modem_preset;
    resolvedPath.usePreset = loraConfig.use_preset;
    resolvedPath.frequencyMHz = getFreq();
    resolvedPath.frequencyOffsetMHz = loraConfig.frequency_offset;
    resolvedPath.bandwidthKHz = bw;
    resolvedPath.spreadFactor = sf;
    resolvedPath.codingRate = cr;
    resolvedPath.power = power;
    resolvedPath.rxGain = loraConfig.sx126x_rx_boosted_gain;
    resolvedPath.fem = (uint8_t)loraConfig.fem_lna_mode;
    resolvedPath.preambleLength = preambleLength;
    resolvedPath.slot = loraConfig.override_frequency ? RADIO_PATH_SLOT_OVERRIDE : channel_num;
    resolvedPath.flags = RADIO_PATH_FLAG_EXPLICIT_HEADER | RADIO_PATH_FLAG_CRC;
    if (radioPathLdroEnabled(sf, bw))
        resolvedPath.flags |= RADIO_PATH_FLAG_LDRO;
    if (newRegion->wideLora)
        resolvedPath.flags |= RADIO_PATH_FLAG_WIDE_LORA;
    slotTimeMsec = computeSlotTimeMsec();
    preambleTimeMsec = preambleLength * (pow_of_2(sf) / bw);

    LOG_INFO("Radio freq=%.3f, config.lora.frequency_offset=%.3f", freq, loraConfig.frequency_offset);
    LOG_INFO("Set radio: region=%s, name=%s, config=%u, ch=%d, power=%d", newRegion->name, channelName, loraConfig.modem_preset,
             channel_num, power);
    LOG_INFO("newRegion->freqStart -> newRegion->freqEnd: %f -> %f (%f MHz)", newRegion->freqStart, newRegion->freqEnd,
             newRegion->freqEnd - newRegion->freqStart);
    LOG_INFO("numFreqSlots: %u x %.3fkHz", numFreqSlots, bw);
    if (newRegion->overrideSlot > 0) {
        LOG_INFO("Region explicit override slot: %d", newRegion->overrideSlot);
    } else if (newRegion->overrideSlot == OVERRIDE_SLOT_PRESET_HASH) {
        LOG_INFO("Use region preset name hash for slot");
    }
    LOG_INFO("channel_num: %d", channel_num + 1);
    LOG_INFO("frequency: %f", getFreq());
    LOG_INFO("Slot time: %u msec, preamble time: %u msec", slotTimeMsec, preambleTimeMsec);
    return true;
} // end of applyModemConfig
#else
bool RadioInterface::applyModemConfig()
{
    meshtastic_Config_LoRaConfig &loraConfig = config.lora;
    RadioPathResolution res;
    RadioPathResolveOptions options = radioPathResolveOptions();
    options.ownSettings = true;
    if (!resolveRadioPath(loraConfig, rawPrimaryChannelName(), options, true, res)) {
        LOG_ERROR("Invalid LoRa config: no RF path");
        return false;
    }
    applyPathSnapshot(res.path, radioPathService.leadPath());
    const RadioPath &path = resolvedPath;
    uses_default_frequency_slot = res.usesDefaultFrequencySlot;
    uses_custom_channel_name = res.customChannelName;
    const uint32_t channel_num = path.slot == RADIO_PATH_SLOT_OVERRIDE ? (uint32_t)-1 : path.slot;

    const char *presetName = DisplayFormatters::getModemPresetDisplayName(loraConfig.modem_preset, false, loraConfig.use_preset);
    const char *rawPrimary = rawPrimaryChannelName();
    const char *channelName = (rawPrimary && *rawPrimary) ? rawPrimary : presetName;
    const RegionInfo *pathRegion = getRegion(path.region);
    const uint32_t numFreqSlots = radioPathFrequencySlotCount(loraConfig, pathRegion);
    LOG_INFO("Radio freq=%.3f, offset=%.3f", path.frequencyMHz - path.frequencyOffsetMHz, path.frequencyOffsetMHz);
    LOG_INFO("Set radio: %s/%s preset %u ch %d pwr %d", pathRegion->name, channelName, path.preset, channel_num, power);
    LOG_INFO("newRegion->freqStart -> newRegion->freqEnd: %f -> %f (%f MHz)", pathRegion->freqStart, pathRegion->freqEnd,
             pathRegion->freqEnd - pathRegion->freqStart);
    LOG_INFO("numFreqSlots: %u x %.3fkHz", numFreqSlots, bw);
    if (pathRegion->overrideSlot > 0) {
        LOG_INFO("Region explicit override slot: %d", pathRegion->overrideSlot);
    } else if (pathRegion->overrideSlot == OVERRIDE_SLOT_PRESET_HASH) {
        LOG_INFO("Use region preset name hash for slot");
    }
    LOG_INFO("channel_num: %d", channel_num + 1);
    LOG_INFO("frequency: %f", getFreq());
    LOG_INFO("Slot time: %u msec, preamble time: %u msec", slotTimeMsec, preambleTimeMsec);
    return true;
} // end of applyModemConfig
#endif

/** Slottime is the time to detect a transmission has started, consisting of:
  - CAD duration;
  - roundtrip air propagation time (assuming max. 30km between nodes);
  - Tx/Rx turnaround time (maximum of SX126x and SX127x);
  - MAC processing time (measured on T-beam) */
uint8_t RadioInterface::getCadSymbolCount() const
{
    return getRegion(resolvedPath.region)->wideLora ? getCadSymbolCountWideLora() : getCadSymbolCountSubGhz();
}

uint32_t RadioInterface::computeSlotTimeMsec()
{
    return slotTimeForPath(resolvedPath);
}

uint32_t RadioInterface::slotTimeForPath(const RadioPath &path) const
{
    float sumPropagationTurnaroundMACTime = 0.2 + 0.4 + 7;              // in milliseconds
    float symbolTime = pow_of_2(path.spreadFactor) / path.bandwidthKHz; // in milliseconds
    const RegionInfo *region = getRegion(path.region);
    const bool wide = region && region->wideLora;
    const uint8_t cad = wide ? getCadSymbolCountWideLora() : getCadSymbolCountSubGhz();

    if (wide) {
        // SX1280 datasheet rev 3.3: CAD duration = (cadSymbolNum + (2*SF + 3) / 32) * Ts, the trailing
        // term being the post-scan processing window. Float division: as ints it truncates to 0 for
        // every legal SF. SX1280, LR1120 and LR2021 all run here, so take the count from the driver.
        return (cad + (2.0f * path.spreadFactor + 3) / 32) * symbolTime + sumPropagationTurnaroundMACTime;
    } else {
        // CAD duration for SX127x is max. 2.25 symbols, for SX126x it is number of symbols + 0.5 symbol.
        // getCadSymbolCount() reports the symbols the scan really runs.
        return max(2.25, cad + 0.5) * symbolTime + sumPropagationTurnaroundMACTime;
    }
}

uint32_t RadioInterface::slotTimeForPathRef(const PathRef &pathRef) const
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    if (!radioPathService.singlePath()) {
        RadioPath path;
        if (pathRef.valid() && radioPathService.resolve(pathRef, path))
            return slotTimeForPath(path);
    }
#else
    (void)pathRef;
#endif
    return slotTimeMsec;
}

uint32_t RadioInterface::slotTimeForPacket(const meshtastic_MeshPacket *p) const
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    if (p && !radioPathService.singlePath()) {
        PacketContext ctx;
        if (packetPool.lookupPacketContext(p, ctx) == PacketContextLookup::Present && ctx.path.valid())
            return slotTimeForPathRef(ctx.path);
    }
#else
    (void)p;
#endif
    return slotTimeMsec;
}

/**
 * Convert the resolved path's regional power to chip output: FEM/PA compensation once, then chip limits.
 * Starts from the immutable path each call so a re-init cannot subtract compensation twice.
 */
void RadioInterface::limitPower(int8_t loraMaxPower, int8_t loraMinPower)
{
    // Work in int: subtracting PA gain from a very negative request would wrap int8_t to a high drive.
    int txPower = resolvedPath.power; // Regional limit already applied to the resolved path

#if HAS_LORA_FEM
    if (!devicestate.owner.is_licensed) {
        txPower = loraFEMInterface.powerConversion(txPower);
    }
#else
// todo:All entries containing "lora fem" are grouped together above.
#ifdef ARCH_PORTDUINO
    size_t num_pa_points = portduino_config.num_pa_points;
    const uint16_t *tx_gain = portduino_config.tx_gain_lora;
#else
    size_t num_pa_points = NUM_PA_POINTS;
    const uint16_t tx_gain[NUM_PA_POINTS] = {TX_GAIN_LORA};
#endif

    if (num_pa_points == 1) {
        if (tx_gain[0] > 0 && !devicestate.owner.is_licensed) {
            LOG_INFO("Requested Tx power: %d dBm; Device LoRa Tx gain: %d dB", txPower, tx_gain[0]);
            txPower -= tx_gain[0];
        }
    } else if (!devicestate.owner.is_licensed) {
        // we have an array of PA gain values.  Find the highest power setting that works.
        for (int radio_dbm = 0; radio_dbm < (int)num_pa_points; radio_dbm++) {
            if (((radio_dbm + tx_gain[radio_dbm]) > txPower) ||
                ((radio_dbm == (int)(num_pa_points - 1)) && ((radio_dbm + tx_gain[radio_dbm]) <= txPower))) {
                // we've exceeded the power limit, or hit the max we can do
                LOG_INFO("Requested Tx power: %d dBm; Device LoRa Tx gain: %d dB", txPower, tx_gain[radio_dbm]);
                txPower -= tx_gain[radio_dbm];
                break;
            }
        }
    }
#endif
    if (txPower > loraMaxPower) // Clamp power to maximum defined level
        txPower = loraMaxPower;
    if (txPower < loraMinPower) // INT8_MIN unless the driver passes its own floor
        txPower = loraMinPower;
    power = (int8_t)txPower;

    LOG_INFO("Final Tx power: %d dBm", power);
}

void RadioInterface::deliverToReceiver(meshtastic_MeshPacket *p, const RxContext &rx)
{
    if (router) {
        p->transport_mechanism = loraTransportFor(radioIndex);
        if (rxContextIsValid(rx)) {
            if (!radioPathService.bindRxContext(p, rx)) {
                LOG_WARN("Drop RX 0x%08x: stale path", p->id);
                packetPool.release(p);
                return;
            }
        } else if ((rx.flags & RX_CONTEXT_PHYSICAL) && !radioPathService.bindUnknownRxCapture(p, rx)) {
            LOG_WARN("Drop RX 0x%08x: untaggable capture", p->id);
            packetPool.release(p);
            return;
        }
        router->enqueueReceivedMessage(p);
    }
}

/***
 * given a packet set sendingPacket and decode the protobufs into radiobuf.  Returns # of payload bytes to send
 */
size_t RadioInterface::beginSending(meshtastic_MeshPacket *p)
{
    assert(!sendingPacket);
    const size_t numbytes = encodeRadioBuffer(p);
    sendingPacket = p;
    return numbytes;
}

size_t RadioInterface::encodeRadioBuffer(meshtastic_MeshPacket *p)
{
    // LOG_DEBUG("Send queued packet on mesh (txGood=%d,rxGood=%d,rxBad=%d)", rf95.txGood(), rf95.rxGood(), rf95.rxBad());
    assert(p->which_payload_variant == meshtastic_MeshPacket_encrypted_tag); // It should have already been encoded by now

    radioBuffer.header.from = p->from;
    radioBuffer.header.to = p->to;
    radioBuffer.header.id = p->id;
    radioBuffer.header.channel = p->channel;
    radioBuffer.header.next_hop = p->next_hop;
    radioBuffer.header.relay_node = p->relay_node;
    if (p->hop_limit > HOP_MAX) {
        LOG_WARN("hop limit %d too high, set to %d", p->hop_limit, HOP_RELIABLE);
        p->hop_limit = HOP_RELIABLE;
    }
    radioBuffer.header.flags =
        p->hop_limit | (p->want_ack ? PACKET_FLAGS_WANT_ACK_MASK : 0) | (p->via_mqtt ? PACKET_FLAGS_VIA_MQTT_MASK : 0);
    radioBuffer.header.flags |= (p->hop_start << PACKET_FLAGS_HOP_START_SHIFT) & PACKET_FLAGS_HOP_START_MASK;

    // if the sender nodenum is zero, that means uninitialized
    assert(radioBuffer.header.from);

    // Oversize is rejected at the radio queue in Router::send(); clamp rather than fail here so this
    // stays a call that always succeeds, with no failure return for startSend() to unwind.
    size_t payloadLen = p->encrypted.size;
    if (payloadLen > MAX_RADIO_PAYLOAD_LEN) {
        LOG_ERROR("Payload %u exceeds radioBuffer capacity %u, truncate", (unsigned)payloadLen, (unsigned)MAX_RADIO_PAYLOAD_LEN);
        payloadLen = MAX_RADIO_PAYLOAD_LEN;
    }

    memcpy(radioBuffer.payload, p->encrypted.bytes, payloadLen);

    return payloadLen + sizeof(PacketHeader);
}
