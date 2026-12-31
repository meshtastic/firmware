#pragma once
#include "PowerFSM.h"
#include "SPILock.h"
#include "UptimeClock.h"
#include "concurrency/OSThread.h"
#include "configuration.h"
#include "main.h"
#include "mesh/Throttle.h"
#include "sleep.h"
#include <memory>

#ifdef HAS_I2S
#include "NodeDB.h"
#include "buzz/SpeakerVolume.h"
#include <AudioFileSourcePROGMEM.h>
#include <AudioGeneratorRTTTL.h>
#include <AudioOutputI2S.h>
#include <ESP8266SAM.h>

// A board with an I2S amplifier opts in by defining AUDIO_AMP_ENABLE(on) in its variant.h to power the
// amp on/off around playback (e.g. an enable pin on an I/O expander). The includes below expose the
// expander instances (io / mcpIoExpander) those macros typically reference.
#ifdef USE_PCA95X5
#include PCA95X5_INC
extern PCA95X5_CLS io;
#endif

#ifdef USE_MCP23017
#include "platform/esp32/ExtensionIOMCP23017.h"
#endif

#define AUDIO_THREAD_INTERVAL_MS 100

#ifndef AUDIO_OUTPUT_GAIN
#define AUDIO_OUTPUT_GAIN 0.2f
#endif

class AudioThread : public concurrency::OSThread
{
  public:
    AudioThread() : OSThread("Audio") { initOutput(); }

    static bool isSpeakerMuted() { return uiconfig.speaker_volume == meshtastic_DeviceUIConfig_SpeakerVolume_VOLUME_MUTE; }

    void applySpeakerVolume() { audioOut->SetGain(AUDIO_OUTPUT_GAIN * speakerVolume::scale(uiconfig.speaker_volume)); }

    bool beginRttl(const void *data, uint32_t len)
    {
        // Enabling the amp can take I2S away from an independent feedback tone.
        if (isSpeakerMuted())
            return false;
        applySpeakerVolume();
        ampEnable(true);
        setCPUFast(true);
        rtttlFile = std::unique_ptr<AudioFileSourcePROGMEM>(new AudioFileSourcePROGMEM(data, len));
        i2sRtttl = std::unique_ptr<AudioGeneratorRTTTL>(new AudioGeneratorRTTTL());
#ifdef AUDIO_RTTTL_SAMPLE_RATE
        i2sRtttl->SetRate(AUDIO_RTTTL_SAMPLE_RATE);
#endif
        if (!i2sRtttl->begin(rtttlFile.get(), audioOut.get())) {
            stop();
            return false;
        }
        playLeadIn();
        return true;
    }

    // Also handles actually playing the RTTTL, needs to be called in loop
    bool isPlaying()
    {
        if (i2sRtttl != nullptr) {
            applySpeakerVolume();
            return i2sRtttl->isRunning() && i2sRtttl->loop();
        }
        return false;
    }

    void stop()
    {
        if (i2sRtttl != nullptr) {
            i2sRtttl->stop();
            i2sRtttl = nullptr;
        }

        rtttlFile = nullptr;

        setCPUFast(false);
        ampEnable(false);
    }

    void readAloud(const char *text)
    {
        if (isSpeakerMuted())
            return;
        applySpeakerVolume();
        if (i2sRtttl != nullptr) {
            i2sRtttl->stop();
            i2sRtttl = nullptr;
        }

        ampEnable(true);
        if (audioOut->begin())
            playLeadIn();
        auto sam = std::unique_ptr<ESP8266SAM>(new ESP8266SAM);
        sam->Say(audioOut.get(), text);
        setCPUFast(false);
        audioOut->stop();
        ampEnable(false);
    }

  protected:
    int32_t runOnce() override
    {
        canSleep = true; // Assume we should not keep the board awake

        // if (i2sRtttl != nullptr && i2sRtttl->isRunning()) {
        //     i2sRtttl->loop();
        // }
#ifdef BOARD_AUDIO_SERVICE
        // Let the board advance short feedback tones on the existing audio scheduler.
        return BOARD_AUDIO_SERVICE(*audioOut);
#else
        return AUDIO_THREAD_INTERVAL_MS;
#endif
    }

  private:
    // Amps like the NS4150 need time to leave shutdown, longer when the enable is an I/O expander write.
    // Without a variant's AUDIO_AMP_SETTLE_MS the short system tones are over before any audio gets out.
    static void ampEnable(bool on)
    {
#ifdef AUDIO_AMP_ENABLE
        AUDIO_AMP_ENABLE(on);
#ifdef AUDIO_AMP_SETTLE_MS
        if (on)
            delay(AUDIO_AMP_SETTLE_MS);
#endif
#else
        (void)on;
#endif
    }

    // A codec that swallows its first frames after power-up defines AUDIO_TAKE_LEAD_IN_MS() (consume-once).
    void playLeadIn()
    {
#ifdef AUDIO_TAKE_LEAD_IN_MS
        const uint32_t leadInMs = AUDIO_TAKE_LEAD_IN_MS();
        if (!leadInMs)
            return;
        const uint32_t until = Time::timerEndsAtMillis(leadInMs);
        int16_t silence[2] = {0, 0};
        while (!Throttle::deadlinePassed(until)) {
            if (!audioOut->ConsumeSample(silence))
                delay(1);
        }
#endif
    }

    void initOutput()
    {
        audioOut = std::unique_ptr<AudioOutputI2S>(new AudioOutputI2S(1, AudioOutputI2S::EXTERNAL_I2S));
        audioOut->SetPinout(DAC_I2S_BCK, DAC_I2S_WS, DAC_I2S_DOUT, DAC_I2S_MCLK);
        applySpeakerVolume();
    };

    std::unique_ptr<AudioGeneratorRTTTL> i2sRtttl = nullptr;
    std::unique_ptr<AudioOutputI2S> audioOut = nullptr;

    std::unique_ptr<AudioFileSourcePROGMEM> rtttlFile = nullptr;
};

#endif
