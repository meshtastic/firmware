#include "configuration.h"

#if HAS_SCREEN
#include "NodeDB.h"
#include "PowerStatus.h"
#include "Screen.h"
#include "draw/UIRenderer.h"
#include <algorithm>

namespace graphics
{
extern FrameCallback *normalFrames;
extern std::vector<MeshModule *> moduleFrames;

bool Screen::supportsIdleScreen() const
{
#if BASEUI_HAS_IDLE_SCREEN
    return useDisplay && dispdev;
#else
    return false;
#endif
}

Screen::IdleFrame Screen::getIdleFrame(size_t index) const
{
    const auto callback = normalFrames[index].target<IdleFrame::DrawFunction>();
    IdleFrame frame{callback ? *callback : nullptr, index < moduleFrames.size() ? moduleFrames[index] : nullptr};
    const auto &p = framesetInfo.positions;
    if (p.firstFavorite != 255 && index >= p.firstFavorite && index <= p.lastFavorite) {
        const size_t favorite = index - p.firstFavorite;
        if (favorite < UIRenderer::favoritedNodes.size())
            frame.node = UIRenderer::favoritedNodes[favorite]->num;
    }
    return frame;
}

void Screen::updateIdleSelection()
{
    idleSelection.update(config.display.has_idle_screen ? std::optional<uint32_t>(config.display.idle_screen) : std::nullopt,
                         frameCount, [this](size_t index) { return getIdleFrame(index); });
}

void Screen::refreshIdleFrame()
{
    setFastFramerate();
    updateUiFrame();
}

void Screen::updateIdleOverlays()
{
#if BASEUI_HAS_IDLE_SCREEN
    if (!ui)
        return;
    const auto current = ui->getOverlays();
    if (idle) {
        if (!idleOverlaysSaved || current != idleVisibleOverlays.data()) {
            idleSavedOverlays = current;
            idleSavedOverlayCount = ui->getOverlayCount();
            idleOverlaysSaved = true;
        }
        idleVisibleOverlays.clear();
        idleVisibleOverlays.reserve(idleSavedOverlayCount);
        for (uint8_t i = 0; i < idleSavedOverlayCount; ++i) {
            if (idleSavedOverlays[i] != UIRenderer::drawNavigationBar)
                idleVisibleOverlays.push_back(idleSavedOverlays[i]);
        }
        ui->setOverlays(idleVisibleOverlays.data(), idleVisibleOverlays.size());
    } else if (idleOverlaysSaved) {
        // A newer registration takes precedence over the saved list.
        if (current == idleVisibleOverlays.data())
            ui->setOverlays(idleSavedOverlays, idleSavedOverlayCount);
        idleOverlaysSaved = false;
    }
#endif
}

bool Screen::setIdle(bool idle)
{
    if (!idle) {
        if (this->idle) {
            this->idle = false;
            updateLastScreenTransition();
            updateIdleOverlays();
            if (showingNormalScreen) {
                UIRenderer::notifyScreenWoke();
                refreshIdleFrame();
            }
            setDisplayBrightness(brightness);
        }
        return false;
    }

    if (supportsIdleScreen() && config.display.has_idle_screen && hasBrightness() && enqueueCmd(ScreenCmd{.cmd = Cmd::SET_IDLE}))
        return true;

    setOn(false);
    return false;
}

void Screen::handleIdle()
{
    updateIdleSelection();
    if (!supportsIdleScreen() || !showingNormalScreen || !ui || isInteractionBusy() || error_code ||
        idleSelection.getPosition() < 0 || !powerStatus || !powerStatus->isInitialized() ||
        config.device.role != meshtastic_Config_DeviceConfig_Role_CLIENT || config.power.is_power_saving || !hasBrightness()) {
        handleSetOn(false);
        return;
    }

    const int percent = powerStatus->getBatteryChargePercent();
    if (!powerStatus->getHasUSB() && percent != 101 && !(percent < 100 && powerStatus->getIsCharging())) {
        handleSetOn(false);
        return;
    }
    if (!screenOn)
        handleSetOn(true);
    const bool enteringIdle = !idle;

    if (ui->getUiState()->currentFrame != idleSelection.getPosition()) {
        ui->switchToFrame(idleSelection.getPosition());
        setFastFramerate();
    }
    idle = true;
    if (enteringIdle) {
        refreshIdleFrame();
        setDisplayBrightness(std::min<uint8_t>(brightness, 16));
    }
}

void Screen::showIdleScreenMenu()
{
#if BASEUI_HAS_IDLE_SCREEN
    // Banner options outlive this call; retain labels and the exact frames the user was offered.
    static std::vector<std::string> labels;
    static std::vector<const char *> options;
    static std::vector<IdleFrame> frames;
    static const char *error = nullptr;
    labels = {"Back", "Screen Off"};
    frames.clear();
    updateIdleSelection();
    int selected = 1;
    for (size_t i = 0; i < frameCount && labels.size() < 127; ++i) {
        const auto frame = getIdleFrame(i);
        const char *name = frame.module && frame.module->getUIFrameName() ? frame.module->getUIFrameName() : frameTitles[i];
        if (strcmp(name, "EnvironmentTelemetry") == 0)
            name = "Environment";
        labels.push_back(std::to_string(i) + ": " + name);
        frames.push_back(frame);
        if (static_cast<int>(i) == idleSelection.getPosition())
            selected = labels.size() - 1;
    }
    options.clear();
    for (const auto &label : labels)
        options.push_back(label.c_str());

    BannerOverlayOptions banner;
    banner.message = error ? error : "Idle Screen";
    error = nullptr;
    banner.optionsArrayPtr = options.data();
    banner.optionsCount = options.size();
    banner.InitialSelected = selected;
    banner.bannerCallback = [](int picked) {
        if (picked == 0) {
            menuHandler::menuQueue = menuHandler::ScreenOptionsMenu;
            screen->runNow();
            return;
        }
        if (picked < 0 || static_cast<size_t>(picked) >= options.size())
            return;
        const auto previous = config.display;
        if (picked == 1) {
            config.display.has_idle_screen = false;
            config.display.idle_screen = 0;
        } else {
            int position = -1;
            for (size_t i = 0; i < screen->frameCount; ++i) {
                if (screen->getIdleFrame(i) == frames[picked - 2]) {
                    position = i;
                    break;
                }
            }
            if (position < 0) {
                error = "Screen unavailable";
                menuHandler::menuQueue = menuHandler::IdleScreenMenu;
                screen->runNow();
                return;
            }
            config.display.has_idle_screen = true;
            config.display.idle_screen = position;
        }
        const bool changed = config.display.has_idle_screen != previous.has_idle_screen ||
                             (config.display.has_idle_screen && config.display.idle_screen != previous.idle_screen);
        if (changed && !nodeDB->saveToDisk(SEGMENT_CONFIG)) {
            config.display = previous;
            error = "Failed to save";
            menuHandler::menuQueue = menuHandler::IdleScreenMenu;
            screen->runNow();
            return;
        }
        screen->idleSelection.reset();
        screen->updateIdleSelection();
    };
    showOverlayBanner(banner);
#endif
}

} // namespace graphics
#endif
