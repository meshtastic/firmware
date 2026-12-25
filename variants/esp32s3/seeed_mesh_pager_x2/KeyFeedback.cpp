#include "configuration.h"

#ifdef SEEED_MESHPAGER_X2
#include "NodeDB.h"
#include "input/InputBroker.h"
#include "main.h"

namespace
{
constexpr uint32_t FEEDBACK_POLL_MS = 2;
constexpr uint32_t PLAYBACK_TIMEOUT_MS = 600;
constexpr unsigned SILENCE_BATCH_SIZE = 512;

// Input and audio run on the same cooperative scheduler. Keep only the most recent pending tone.
const char *pendingTone = nullptr;
std::unique_ptr<AudioFileSourcePROGMEM> source;
std::unique_ptr<AudioGeneratorRTTTL> player;
uint32_t startedAt = 0;
uint32_t leadInMs = 0;

const char *keyTone(input_broker_event key)
{
    // Match the I2S key tones in buzz.cpp, including the trailing rest for DMA.
    switch (key) {
    case INPUT_BROKER_SELECT:
        return "tone:d=32,o=4,b=240:16b4,32p";
    case INPUT_BROKER_CANCEL:
        return "tone:d=32,o=4,b=240:32a4,32p";
    case INPUT_BROKER_UP:
    case INPUT_BROKER_DOWN:
    case INPUT_BROKER_LEFT:
    case INPUT_BROKER_RIGHT:
        return "tone:d=32,o=4,b=240:32a#4,32p";
    default:
        return nullptr;
    }
}

void stopTone()
{
    player->stop();
    player.reset();
    source.reset();
    setCPUFast(false);
}
} // namespace

bool x2HandleFeedback(const InputEvent *event)
{
    if (!audioThread || !moduleConfig.external_notification.use_i2s_as_buzzer || !event->source ||
        strcmp(event->source, "KeypadInput") != 0)
        return false;

    const char *request = keyTone(event->inputEvent);
    if (!request)
        return false;

    // Consume feedback during notifications or warm-up without delaying the input event.
    if (player ? Throttle::isWithinTimespanMs(startedAt, leadInMs) : x2AudioBusy())
        return true;

    pendingTone = request;
    audioThread->setIntervalFromNow(0);
    return true;
}

bool x2FeedbackActive()
{
    return player != nullptr;
}

uint32_t x2CancelFeedback()
{
    pendingTone = nullptr;
    if (!player)
        return 0;

    const uint32_t remaining = Throttle::remainingMs(startedAt, leadInMs);
    stopTone();
    return remaining;
}

int32_t x2ServiceFeedback(AudioOutputI2S &out)
{
    if (!player) {
        if (!pendingTone)
            return AUDIO_THREAD_INTERVAL_MS;

        const char *request = pendingTone;
        pendingTone = nullptr;
        // The buzzer mode may have changed since the key event was queued.
        const auto mode = config.device.buzzer_mode;
        if (x2AudioBusy() || mode == meshtastic_Config_DeviceConfig_BuzzerMode_DISABLED ||
            mode == meshtastic_Config_DeviceConfig_BuzzerMode_NOTIFICATIONS_ONLY ||
            mode == meshtastic_Config_DeviceConfig_BuzzerMode_DIRECT_MSG_ONLY)
            return AUDIO_THREAD_INTERVAL_MS;

        x2SetPlaybackPower(true);
        setCPUFast(true);
        source = std::make_unique<AudioFileSourcePROGMEM>(request, strlen(request));
        player = std::make_unique<AudioGeneratorRTTTL>();
        if (!player->begin(source.get(), &out)) {
            stopTone();
            x2SetPlaybackPower(false);
            return AUDIO_THREAD_INTERVAL_MS;
        }
        leadInMs = x2TakeCodecLeadInMs();
        startedAt = Time::getMillis();
    }

    const uint32_t elapsed = Time::getMillis() - startedAt;
    if (elapsed < leadInMs) {
        // Keep the codec clocked, yielding when the DMA buffer is full or the batch is complete.
        int16_t silence[2] = {};
        for (unsigned i = 0; i < SILENCE_BATCH_SIZE; ++i) {
            if (!out.ConsumeSample(silence))
                break;
        }
    } else if (elapsed - leadInMs >= PLAYBACK_TIMEOUT_MS || !player->loop()) {
        stopTone();
        x2SetPlaybackPower(false);
        return pendingTone ? FEEDBACK_POLL_MS : AUDIO_THREAD_INTERVAL_MS;
    }
    return FEEDBACK_POLL_MS;
}
#endif
