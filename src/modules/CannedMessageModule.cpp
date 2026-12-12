#include "configuration.h"
#if ARCH_PORTDUINO
#include "PortduinoGlue.h"
#endif
#if HAS_SCREEN
#include "CannedMessageModule.h"
#include "Channels.h"
#include "FSCommon.h"
#include "MeshRadio.h"
#include "MeshService.h"
#include "MessageStore.h"
#include "NodeDB.h"
#include "SPILock.h"
#include "WaypointUtils.h" // utf8FromCodepoint
#include "buzz.h"
#include "detect/ScanI2C.h"
#include "gps/RTC.h"
#include "graphics/EmoteRenderer.h"
#include "graphics/Screen.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/draw/MessageRenderer.h"
#include "graphics/draw/NotificationRenderer.h"
#include "graphics/draw/UIRenderer.h"
#include "graphics/emotes.h"
#include "graphics/fontpack/StrokeInput.h"
#include "graphics/fontpack/cyrillic.h"
#include "graphics/images.h"
#include "input/SerialKeyboard.h"
#include "main.h" // for cardkb_found
#include "mesh/generated/meshtastic/cannedmessages.pb.h"
#include "meshUtils.h"
#include "modules/AdminModule.h"
#include "modules/AtakPluginModule.h"
#include "modules/ExternalNotificationModule.h" // for buzzer control
extern MessageStore messageStore;
#if HAS_TRACKBALL
#include "input/TrackballInterruptImpl1.h"
#endif
#if !MESHTASTIC_EXCLUDE_GPS
#include "GPS.h"
#endif
#if defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS) && !defined(MESHTASTIC_INCLUDE_INKHUD)
#include "graphics/BaseUIEInkDisplay.h" // NicheGraphics-backed BaseUI e-ink adapter
#elif defined(USE_EINK) && defined(USE_EINK_DYNAMICDISPLAY)
#include "graphics/EInkDynamicDisplay.h" // To select between full and fast refresh on E-Ink displays
#endif

#ifndef INPUTBROKER_MATRIX_TYPE
#define INPUTBROKER_MATRIX_TYPE 0
#endif

#include "graphics/ScreenFonts.h"
#include <Throttle.h>
#include <climits>

// Remove Canned message screen if no action is taken for some milliseconds
#define INACTIVATE_AFTER_MS 20000

namespace graphics
{
extern int bannerSignalBars;
}
extern ScanI2C::DeviceAddress cardkb_found;
extern bool osk_found;

static const char *cannedMessagesConfigFile = "/prefs/cannedConf.proto";
static NodeNum lastDest = NODENUM_BROADCAST;
static uint8_t lastChannel = 0;
static bool lastDestSet = false;

meshtastic_CannedMessageModuleConfig cannedMessageModuleConfig;

CannedMessageModule *cannedMessageModule;

CannedMessageModule::CannedMessageModule()
    : SinglePortModule("canned", meshtastic_PortNum_TEXT_MESSAGE_APP), concurrency::OSThread("CannedMessage")
{
    this->loadProtoForModule();
    if ((this->splitConfiguredMessages() <= 0) && (cardkb_found.address == 0x00) && !INPUTBROKER_MATRIX_TYPE) {
        LOG_INFO("CannedMessage: none configured, disabled");
        this->updateState(CANNED_MESSAGE_RUN_STATE_DISABLED);
        disable();
    } else if (!inputBroker) {
        LOG_INFO("CannedMessage: no InputBroker, disabled");
        this->updateState(CANNED_MESSAGE_RUN_STATE_DISABLED);
        disable();
    } else {
        LOG_INFO("CannedMessageModule is enabled");
        moduleConfig.canned_message.enabled = true;
        this->inputObserver.observe(inputBroker);
    }
}

// TAK_TRACKER sends channel broadcasts only
static bool allowsDirectMessages()
{
    return config.device.role != meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;
}

static const char *const NO_DMS_BANNER = "No DMs in TAK Tracker mode";

static bool refusesDirectMessage(NodeNum dest)
{
    if (isBroadcast(dest) || allowsDirectMessages())
        return false;
    LOG_WARN("No DMs in TAK Tracker mode, not sending to 0x%08x", dest);
    return true;
}

void CannedMessageModule::LaunchWithDestination(NodeNum newDest, uint8_t newChannel)
{
    if (refusesDirectMessage(newDest == 0 ? NODENUM_BROADCAST : newDest)) {
        // Shown from runOnce(): a menu banner callback clears any banner raised now
        pendingDmRefusal = true;
        setIntervalFromNow(0);
        return;
    }

    // Do NOT override explicit broadcast replies

    if (newDest == 0) {
        dest = NODENUM_BROADCAST;
    } else {
        dest = newDest;
    }
    channel = newChannel;

    lastDest = dest;
    lastChannel = channel;
    lastDestSet = true;

    // Upon activation, highlight "[Select Destination]"
    int selectDestination = 0;
    for (int i = 0; i < messagesCount; ++i) {
        if (strcmp(messages[i], "[Select Destination]") == 0) {
            selectDestination = i;
            break;
        }
    }
    currentMessageIndex = selectDestination;

    // This triggers the canned message list
    updateState(CANNED_MESSAGE_RUN_STATE_ACTIVE, true);
    UIFrameEvent e;
    e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
    notifyObservers(&e);

    LOG_TRACE("[CannedMessage] LaunchWithDestination dest=0x%08x ch=%d", dest, channel);
}

bool CannedMessageModule::insertFreetext(const String &text)
{
    if (this->freetext.length() + text.length() > maxFreetextBytes())
        return false;
    if (this->cursor > this->freetext.length())
        this->cursor = this->freetext.length();
    if (this->cursor == this->freetext.length()) {
        this->freetext += text;
    } else {
        this->freetext = this->freetext.substring(0, this->cursor) + text + this->freetext.substring(this->cursor);
    }
    this->cursor += text.length();
    return true;
}

// Compose through the on-screen keyboard used by devices without a physical one
// (rotary encoder, trackball, joystick). Returns false when no such keyboard exists,
// so callers can fall back to the plain freetext screen.
bool CannedMessageModule::showOnScreenKeyboard()
{
    if (!osk_found || !screen)
        return false;

    char headerBuffer[64];
    if (this->dest == NODENUM_BROADCAST) {
        snprintf(headerBuffer, sizeof(headerBuffer), "To: #%s", channels.getName(this->channel));
    } else {
        snprintf(headerBuffer, sizeof(headerBuffer), "To: @%s", getNodeName(this->dest));
    }
    screen->showTextInput(headerBuffer, "", 300000, [this](const std::string &text) {
        if (!text.empty()) {
            this->freetext = text.c_str();
            this->payload = CANNED_MESSAGE_RUN_STATE_FREETEXT;
            updateState(CANNED_MESSAGE_RUN_STATE_SENDING_ACTIVE);
            currentMessageIndex = -1;

            UIFrameEvent e;
            e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
            this->notifyObservers(&e);
            screen->forceDisplay();

            setIntervalFromNow(500);
            return;
        } else {
            // Don't delete virtual keyboard immediately - it might still be executing
            // Instead, just clear the callback and reset banner to stop input processing
            graphics::NotificationRenderer::textInputCallback = nullptr;
            graphics::NotificationRenderer::resetBanner();

            // Return to inactive state
            this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
            this->currentMessageIndex = -1;
            this->freetext = "";
            this->cursor = 0;

            // Force display update to show normal screen
            UIFrameEvent e;
            e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
            this->notifyObservers(&e);
            screen->forceDisplay();

            // Schedule cleanup for next loop iteration to ensure safe deletion
            setIntervalFromNow(50);
            return;
        }
    });

    return true;
}

void CannedMessageModule::LaunchFreetextWithDestination(NodeNum newDest, uint8_t newChannel)
{
    if (refusesDirectMessage(newDest == 0 ? NODENUM_BROADCAST : newDest)) {
        pendingDmRefusal = true;
        setIntervalFromNow(0);
        return;
    }

    // Do NOT override explicit broadcast replies

    if (newDest == 0) {
        dest = NODENUM_BROADCAST;
    } else {
        dest = newDest;
    }
    channel = newChannel;

    lastDest = dest;
    lastChannel = channel;
    lastDestSet = true;

#if !defined(USE_VIRTUAL_KEYBOARD)
    // The freetext screen needs real key input, so devices without a physical keyboard
    // compose on the on-screen keyboard instead. Open it from runOnce() rather than here:
    // menus call us from a banner callback, and the banner is torn down as soon as that
    // callback returns, which would take the keyboard down with it.
    if (!kb_found && osk_found && screen) {
        pendingOskLaunch = true;
        setIntervalFromNow(0);
        LOG_TRACE("[CannedMessage] LaunchFreetextWithDestination (OSK) dest=0x%08x ch=%d", dest, channel);
        return;
    }
#endif

    updateState(CANNED_MESSAGE_RUN_STATE_FREETEXT, true);
    UIFrameEvent e;
    e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
    notifyObservers(&e);

    LOG_TRACE("[CannedMessage] LaunchFreetextWithDestination dest=0x%08x ch=%d", dest, channel);
}

// Whether sendText PKC-encrypts a message to dest
static bool sendsAsPki(NodeNum dest)
{
    const meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(dest);
    return node && node->num != nodeDB->getNodeNum() && nodeInfoLiteHasUser(node) && node->public_key.size == 32;
}

static bool returnToCannedList = false;
bool hasKeyForNode(const meshtastic_NodeInfoLite *node)
{
    return nodeInfoLiteHasUser(node) && node->public_key.size > 0;
}
/**
 * @brief Items in array this->messages will be set to be pointing on the right
 *     starting points of the string this->messageStore
 *
 * @return int Returns the number of messages found.
 */

int CannedMessageModule::splitConfiguredMessages()
{
    int i = 0;

    String canned_messages = cannedMessageModuleConfig.messages;

    // Copy all message parts into the buffer
    strncpy(this->messageBuffer, canned_messages.c_str(), sizeof(this->messageBuffer));

    // Temporary array to allow for insertion
    const char *tempMessages[CANNED_MESSAGE_MODULE_MESSAGE_MAX_COUNT + 3] = {0};
    int tempCount = 0;
    // Insert at position 0 (top)
    tempMessages[tempCount++] = "[Select Destination]";
#if defined(USE_VIRTUAL_KEYBOARD)
    // Add a "Free Text" entry at the top if using a touch screen virtual keyboard
    tempMessages[tempCount++] = "[-- Free Text --]";
#else
    if (osk_found && screen) {
        tempMessages[tempCount++] = "[-- Free Text --]";
    }
#endif

    // First message always starts at buffer start
    tempMessages[tempCount++] = this->messageBuffer;
    int upTo = strlen(this->messageBuffer) - 1;

    // Walk buffer, splitting on '|'
    while (i < upTo) {
        if (this->messageBuffer[i] == '|') {
            this->messageBuffer[i] = '\0'; // End previous message
            if (tempCount >= CANNED_MESSAGE_MODULE_MESSAGE_MAX_COUNT - 1)
                break;
            tempMessages[tempCount++] = (this->messageBuffer + i + 1);
        }
        i += 1;
    }

    // Add [Exit] as the last entry
    tempMessages[tempCount++] = "[Exit]";

    // Copy to the member array
    for (int k = 0; k < tempCount; ++k) {
        this->messages[k] = (char *)tempMessages[k];
    }
    this->messagesCount = tempCount;

    return this->messagesCount;
}
void CannedMessageModule::drawHeader(OLEDDisplay *display, int16_t x, int16_t y, char *buffer)
{
    (void)buffer;

    char header[96];
    if (this->dest == NODENUM_BROADCAST) {
        const char *channelName = channels.getName(this->channel);
        snprintf(header, sizeof(header), "To: #%s", channelName ? channelName : "?");
    } else {
        snprintf(header, sizeof(header), "To: @%s", getNodeName(this->dest));
    }

    // First row of text: inset horizontally by the header L/R margin and pushed down by the header margin
    const int headerX = x + BASEUI_HEADER_LR_MARGIN;
    const int headerY = y + BASEUI_HEADER_MARGIN;
    const int maxWidth = std::max(0, display->getWidth() - headerX - BASEUI_HEADER_LR_MARGIN);
    char truncatedHeader[96];
    graphics::UIRenderer::truncateStringWithEmotes(display, header, truncatedHeader, sizeof(truncatedHeader), maxWidth);
    graphics::UIRenderer::drawStringWithEmotes(display, headerX, headerY, truncatedHeader, FONT_HEIGHT_SMALL, 1, false);
}

void CannedMessageModule::resetSearch()
{
    int previousDestIndex = destIndex;

    searchQuery = "";
    updateDestinationSelectionList();

    // Adjust scrollIndex so previousDestIndex is still visible
    int totalEntries = activeChannelIndices.size() + filteredNodes.size();
    this->visibleRows = (displayHeight - FONT_HEIGHT_SMALL * 2) / FONT_HEIGHT_SMALL;
    if (this->visibleRows < 1)
        this->visibleRows = 1;
    int maxScrollIndex = std::max(0, totalEntries - visibleRows);
    scrollIndex = std::min(std::max(previousDestIndex - (visibleRows / 2), 0), maxScrollIndex);

    lastUpdateMillis = millis();
    requestFocus();
}
void CannedMessageModule::updateDestinationSelectionList()
{
    static size_t lastNumMeshNodes = 0;
    static String lastSearchQuery = "";

    size_t numMeshNodes = nodeDB->getNumMeshNodes();
    bool nodesChanged = (numMeshNodes != lastNumMeshNodes);
    lastNumMeshNodes = numMeshNodes;

    // Early exit if nothing changed
    if (searchQuery == lastSearchQuery && !nodesChanged)
        return;
    lastSearchQuery = searchQuery;
    needsUpdate = false;

    this->filteredNodes.clear();
    this->activeChannelIndices.clear();

    NodeNum myNodeNum = nodeDB->getNodeNum();
    String lowerSearchQuery = searchQuery;
    lowerSearchQuery.toLowerCase();

    // Preallocate space to reduce reallocation
    this->filteredNodes.reserve(numMeshNodes);

    for (size_t i = 0; allowsDirectMessages() && i < numMeshNodes; ++i) {
        meshtastic_NodeInfoLite *node = nodeDB->getMeshNodeByIndex(i);
        if (!node || node->num == myNodeNum || !nodeInfoLiteHasUser(node) || node->public_key.size != 32)
            continue;

        const String &nodeName = node->long_name;

        if (searchQuery.length() == 0) {
            this->filteredNodes.push_back({node, sinceLastSeen(node)});
        } else {
            // Avoid unnecessary lowercase conversion if already matched
            String lowerNodeName = nodeName;
            lowerNodeName.toLowerCase();

            if (lowerNodeName.indexOf(lowerSearchQuery) != -1) {
                this->filteredNodes.push_back({node, sinceLastSeen(node)});
            }
        }
    }

    // Populate active channels
    std::vector<String> seenChannels;
    seenChannels.reserve(channels.getNumChannels());
    for (uint8_t i = 0; i < channels.getNumChannels(); ++i) {
        String name = channels.getName(i);
        if (name.length() > 0 && std::find(seenChannels.begin(), seenChannels.end(), name) == seenChannels.end()) {
            this->activeChannelIndices.push_back(i);
            seenChannels.push_back(name);
        }
    }

    scrollIndex = 0; // Show first result at the top
    destIndex = 0;   // Highlight the first entry
    if (nodesChanged && runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION) {
        LOG_INFO("Nodes changed, forcing UI refresh");
        screen->forceDisplay();
    }
}

static int getRowHeightForEmoteText(const char *text, int minimumHeight, int emoteSpacing = 2)
{
    // Grow the row only when an emote is taller than the font.
    const auto metrics =
        graphics::EmoteRenderer::analyzeLine(nullptr, text ? text : "", 0, graphics::emotes, graphics::numEmotes, emoteSpacing);
    return std::max(minimumHeight, metrics.tallestHeight + 2);
}

static void drawCenteredEmoteText(OLEDDisplay *display, int x, int y, int rowHeight, const char *text, int emoteSpacing = 2)
{
    // Center mixed text and emotes inside the row height.
    const auto metrics = graphics::EmoteRenderer::analyzeLine(nullptr, text ? text : "", FONT_HEIGHT_SMALL, graphics::emotes,
                                                              graphics::numEmotes, emoteSpacing);
    const int contentHeight = std::max(FONT_HEIGHT_SMALL, metrics.tallestHeight);
    const int drawY = y + ((rowHeight - contentHeight) / 2);
    graphics::EmoteRenderer::drawStringWithEmotes(display, x, drawY, text ? text : "", FONT_HEIGHT_SMALL, graphics::emotes,
                                                  graphics::numEmotes, emoteSpacing, false);
}

static size_t firstWrappedTokenLen(const char *text)
{
    // Fall back to one full emote or one UTF-8 glyph when width is tiny.
    if (!text || !*text)
        return 0;

    const size_t textLen = strlen(text);
    size_t matchLen = 0;
    if (graphics::EmoteRenderer::findEmoteAt(text, textLen, 0, matchLen, graphics::emotes, graphics::numEmotes))
        return matchLen;

    return graphics::EmoteRenderer::utf8CharLen(static_cast<uint8_t>(text[0]));
}

// Freetext edits and cursor moves go by whole characters and emotes, so the cursor never lands inside one
static size_t nextTokenBoundary(const String &text, size_t from)
{
    const size_t len = text.length();
    if (from >= len)
        return len;
    return from + std::min(std::max<size_t>(firstWrappedTokenLen(text.c_str() + from), 1), len - from);
}

// The last character or emote boundary before index (0 at the start)
static size_t prevTokenBoundary(const String &text, size_t index)
{
    size_t boundary = 0;
    for (size_t i = 0; i < index && i < text.length(); i = nextTokenBoundary(text, i))
        boundary = i;
    return boundary;
}

// The first character or emote boundary after index (the end of text at most)
static size_t nextTokenBoundaryAfter(const String &text, size_t index)
{
    size_t i = 0;
    while (i <= index && i < text.length())
        i = nextTokenBoundary(text, i);
    return i;
}

// Wrap text onto rows without splitting emotes, calling onLine(offset, line, rowY, rowHeight) for each row: line is the
// row's text, which starts at text[offset]. drawWrappedEmoteText() draws these rows; freetextIndexAt() hit-tests them.
template <typename OnLine>
static void layoutWrappedEmoteText(OLEDDisplay *display, int y, const char *text, int maxWidth, int minimumRowHeight,
                                   int emoteSpacing, OnLine onLine)
{
    if (!display || !text || maxWidth <= 0)
        return;

    constexpr size_t kLineBufferSize = 256;
    char lineBuffer[kLineBufferSize];
    const size_t textLen = strlen(text);
    size_t offset = 0;
    int yCursor = y;

    while (offset < textLen) {
        size_t copied = graphics::EmoteRenderer::truncateToWidth(display, text + offset, lineBuffer, sizeof(lineBuffer), maxWidth,
                                                                 "", graphics::emotes, graphics::numEmotes, emoteSpacing);
        size_t consumed = copied;

        if (copied == 0) {
            consumed = firstWrappedTokenLen(text + offset);
            if (consumed == 0)
                break;

            const size_t fallbackLen = std::min(consumed, sizeof(lineBuffer) - 1);
            memcpy(lineBuffer, text + offset, fallbackLen);
            lineBuffer[fallbackLen] = '\0';
            consumed = fallbackLen;
        } else if (text[offset + copied] != '\0') {
            // Prefer wrapping at the last space when a full line does not fit.
            size_t lastSpace = copied;
            while (lastSpace > 0 && lineBuffer[lastSpace - 1] != ' ')
                --lastSpace;

            if (lastSpace > 0) {
                consumed = lastSpace;
                while (consumed > 0 && lineBuffer[consumed - 1] == ' ')
                    --consumed;
                lineBuffer[consumed] = '\0';
            }
        }

        if (lineBuffer[0]) {
            const int rowHeight = getRowHeightForEmoteText(lineBuffer, minimumRowHeight, emoteSpacing);
            onLine(offset, static_cast<const char *>(lineBuffer), yCursor, rowHeight);
            yCursor += rowHeight;
        }

        offset += std::max<size_t>(consumed, 1);
        while (offset < textLen && text[offset] == ' ')
            ++offset;
    }
}

static void drawWrappedEmoteText(OLEDDisplay *display, int x, int y, const char *text, int maxWidth, int minimumRowHeight,
                                 int emoteSpacing = 2)
{
    layoutWrappedEmoteText(display, y, text, maxWidth, minimumRowHeight, emoteSpacing,
                           [&](size_t, const char *line, int rowY, int rowHeight) {
                               drawCenteredEmoteText(display, x, rowY, rowHeight, line, emoteSpacing);
                           });
}
/**
 * Main input event dispatcher for CannedMessageModule.
 * Routes keyboard/button/touch input to the correct handler based on the current runState.
 * Only one handler (per state) processes each event, eliminating redundancy.
 */
int CannedMessageModule::handleInputEvent(const InputEvent *event)
{
    // Block ALL input if an alert banner is active
    if (screen && screen->isOverlayBannerShowing()) {
        return 0;
    }

    // Tab key: Always allow switching between canned/destination screens
    if (event->kbchar == INPUT_BROKER_MSG_TAB && handleTabSwitch(event))
        return 1;

    // Matrix keypad: If matrix key, trigger action select for canned message
    if (event->inputEvent == INPUT_BROKER_MATRIXKEY) {
        updateState(CANNED_MESSAGE_RUN_STATE_ACTION_SELECT, true);
        payload = INPUT_BROKER_MATRIXKEY;
        currentMessageIndex = event->kbchar - 1;
        lastTouchMillis = millis();
        return 1;
    }

    // Always normalize navigation/select buttons for further handlers
    bool isUp = isUpEvent(event);
    bool isDown = isDownEvent(event);
    bool isSelect = isSelectEvent(event);

    // Route event to handler for current UI state (no double-handling)
    switch (runState) {
    // Node/Channel destination selection mode: Handles character search, arrows, select, cancel, backspace
    case CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION:
        if (handleDestinationSelectionInput(event, isUp, isDown, isSelect))
            return 1;
        return 0; // prevent fall-through to selector input

    // Free text input mode: Handles character input, cancel, backspace, select, etc.
    case CANNED_MESSAGE_RUN_STATE_FREETEXT:
        return handleFreeTextInput(event); // All allowed input for this state

    // Virtual keyboard mode: Show virtual keyboard and handle input

    // If sending, block all input except global/system (handled above)
    case CANNED_MESSAGE_RUN_STATE_SENDING_ACTIVE:
        return 1;

    // If sending, block all input except global/system (handled above)
    case CANNED_MESSAGE_RUN_STATE_EMOTE_PICKER:
        return handleEmotePickerInput(event);

    case CANNED_MESSAGE_RUN_STATE_INACTIVE:
        if (event->inputEvent == INPUT_BROKER_ALT_LONG) {
            LaunchWithDestination(NODENUM_BROADCAST);
            return 1;
        }
        // Space is reserved for advancing frames (handled by Screen), so it must not open the composer
        if (event->kbchar == ' ')
            return 0;
        // Printable char (ASCII) opens free text compose
        if (event->kbchar >= 32 && event->kbchar <= 126) {
            updateState(CANNED_MESSAGE_RUN_STATE_FREETEXT, true);
            UIFrameEvent e;
            e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
            notifyObservers(&e);
            // Immediately process the input in the new state (freetext)
            return handleFreeTextInput(event);
        }
        return 0;
        break;

    // (Other states can be added here as needed)
    default:
        break;
    }

    // If no state handler above processed the event, let the message selector try to handle it
    // (Handles up/down/select on canned message list, exit/return)
    if (handleMessageSelectorInput(event, isUp, isDown, isSelect))
        return 1;

    // Default: event not handled by canned message system, allow others to process
    return 0;
}

void CannedMessageModule::updateState(cannedMessageModuleRunState newState, bool shouldRequestFocus)
{
    runState = newState;
    // Leaving the compose screen (sent, timed out, cancelled): strokes typed, a syllable being composed and a Cyrillic mic
    // prefix stay behind, or the next message would start with them
    if (runState != CANNED_MESSAGE_RUN_STATE_FREETEXT) {
#if HAS_STROKE_INPUT
        graphics::StrokeInput::reset();
#endif
#if HAS_HANGUL_INPUT
        hg_init(&hangul);
        hangulShown = "";
#endif
#if HAS_CYRILLIC_INPUT
        cyrillicPrefix = false;
#endif
    }
    if (inputBroker) {
        if (runState == CANNED_MESSAGE_RUN_STATE_FREETEXT) {
            inputBroker->menuMode =
                false; // Allow any key input to be sent to the message composer instead of being interpreted as menu navigation
        } else {
            inputBroker->menuMode = true; // Re-enable menu navigation for destination selection
        }
    }

    if (shouldRequestFocus) {
        requestFocus();
    }
}

bool CannedMessageModule::isUpEvent(const InputEvent *event)
{
    return event->inputEvent == INPUT_BROKER_UP ||
           ((runState == CANNED_MESSAGE_RUN_STATE_ACTIVE || runState == CANNED_MESSAGE_RUN_STATE_EMOTE_PICKER ||
             runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION) &&
            (event->inputEvent == INPUT_BROKER_LEFT || event->inputEvent == INPUT_BROKER_ALT_PRESS));
}
bool CannedMessageModule::isDownEvent(const InputEvent *event)
{
    return event->inputEvent == INPUT_BROKER_DOWN ||
           ((runState == CANNED_MESSAGE_RUN_STATE_ACTIVE || runState == CANNED_MESSAGE_RUN_STATE_EMOTE_PICKER ||
             runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION) &&
            (event->inputEvent == INPUT_BROKER_RIGHT || event->inputEvent == INPUT_BROKER_USER_PRESS));
}
bool CannedMessageModule::isSelectEvent(const InputEvent *event)
{
    return event->inputEvent == INPUT_BROKER_SELECT;
}

bool CannedMessageModule::handleTabSwitch(const InputEvent *event)
{
    if (event->kbchar != 0x09)
        return false;

    const cannedMessageModuleRunState targetState = (runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION)
                                                        ? CANNED_MESSAGE_RUN_STATE_FREETEXT
                                                        : CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION;

    destIndex = 0;
    scrollIndex = 0;
    if (targetState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION)
        updateDestinationSelectionList();

    updateState(targetState, true);

    UIFrameEvent e;
    e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
    notifyObservers(&e);
    screen->forceDisplay();
    return true;
}

int CannedMessageModule::handleDestinationSelectionInput(const InputEvent *event, bool isUp, bool isDown, bool isSelect)
{
    // Override isDown and isSelect ONLY for destination selector behavior
    if (runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION) {
        if (event->inputEvent == INPUT_BROKER_USER_PRESS) {
            isDown = true;
        } else if (event->inputEvent == INPUT_BROKER_SELECT) {
            isSelect = true;
        }
    }

    if (event->kbchar >= 32 && event->kbchar <= 126 && !isUp && !isDown && event->inputEvent != INPUT_BROKER_LEFT &&
        event->inputEvent != INPUT_BROKER_RIGHT && event->inputEvent != INPUT_BROKER_SELECT) {
        this->searchQuery += (char)event->kbchar;
        needsUpdate = true;
        if ((millis() - lastFilterUpdate) > filterDebounceMs) {
            runOnce(); // update filter immediately
            lastFilterUpdate = millis();
        }
        return 1;
    }

    size_t numMeshNodes = filteredNodes.size();
    int totalEntries = numMeshNodes + activeChannelIndices.size();
    int columns = 1;
    int totalRows = totalEntries;
    int maxScrollIndex = std::max(0, totalRows - visibleRows);
    scrollIndex = clamp(scrollIndex, 0, maxScrollIndex);

    // Handle backspace
    if (event->inputEvent == INPUT_BROKER_BACK) {
        if (searchQuery.length() > 0) {
            searchQuery.remove(searchQuery.length() - 1);
            needsUpdate = true;
            runOnce();
        }
        if (searchQuery.length() == 0) {
            resetSearch();
            needsUpdate = false;
        }
        return 1;
    }

    if (isUp) {
        if (destIndex > 0) {
            destIndex--;
        } else if (totalEntries > 0) {
            destIndex = totalEntries - 1;
        }

        if ((destIndex / columns) < scrollIndex)
            scrollIndex = destIndex / columns;
        else if ((destIndex / columns) >= (scrollIndex + visibleRows))
            scrollIndex = (destIndex / columns) - visibleRows + 1;

        screen->forceDisplay(true);
        return 1;
    }

    if (isDown) {
        if (destIndex + 1 < totalEntries) {
            destIndex++;
        } else if (totalEntries > 0) {
            destIndex = 0;
            scrollIndex = 0;
        }

        if ((destIndex / columns) >= (scrollIndex + visibleRows))
            scrollIndex = (destIndex / columns) - visibleRows + 1;

        screen->forceDisplay(true);
        return 1;
    }

    // SELECT
    if (isSelect) {
        if (destIndex < static_cast<int>(activeChannelIndices.size())) {
            dest = NODENUM_BROADCAST;
            channel = activeChannelIndices[destIndex];
            lastDest = dest;
            lastChannel = channel;
            lastDestSet = true;
        } else {
            int nodeIndex = destIndex - static_cast<int>(activeChannelIndices.size());
            if (nodeIndex >= 0 && nodeIndex < static_cast<int>(filteredNodes.size())) {
                const meshtastic_NodeInfoLite *selectedNode = filteredNodes[nodeIndex].node;
                if (selectedNode) {
                    dest = selectedNode->num;
                    channel = selectedNode->channel;
                    // Already saves here, but for clarity, also:
                    lastDest = dest;
                    lastChannel = channel;
                    lastDestSet = true;
                }
            }
        }

        updateState(returnToCannedList ? CANNED_MESSAGE_RUN_STATE_ACTIVE : CANNED_MESSAGE_RUN_STATE_FREETEXT, true);
        returnToCannedList = false;
        screen->forceDisplay(true);
        return 1;
    }

    // CANCEL
    if (event->inputEvent == INPUT_BROKER_CANCEL || event->inputEvent == INPUT_BROKER_ALT_LONG) {
        updateState(returnToCannedList ? CANNED_MESSAGE_RUN_STATE_ACTIVE : CANNED_MESSAGE_RUN_STATE_FREETEXT, true);
        returnToCannedList = false;
        searchQuery = "";

        // UIFrameEvent e;
        // e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        // notifyObservers(&e);
        screen->forceDisplay(true);
        return 1;
    }

    return 0;
}

bool CannedMessageModule::handleMessageSelectorInput(const InputEvent *event, bool isUp, bool isDown, bool isSelect)
{
    // Override isDown and isSelect ONLY for canned message list behavior
    if (runState == CANNED_MESSAGE_RUN_STATE_ACTIVE) {
        if (event->inputEvent == INPUT_BROKER_USER_PRESS) {
            isDown = true;
        } else if (event->inputEvent == INPUT_BROKER_SELECT) {
            isSelect = true;
        }
    }

    if (runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION)
        return false;

    // Handle Cancel key: go inactive, clear UI state
    if (runState != CANNED_MESSAGE_RUN_STATE_INACTIVE &&
        (event->inputEvent == INPUT_BROKER_CANCEL || event->inputEvent == INPUT_BROKER_ALT_LONG)) {
        updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
        freetext = "";
        cursor = 0;
        payload = 0;
        currentMessageIndex = -1;

        // Notify UI that we want to redraw/close this screen
        UIFrameEvent e;
        e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        notifyObservers(&e);
        screen->forceDisplay();
        return true;
    }

    bool handled = false;

    // Handle up/down navigation
    if (isUp && messagesCount > 0) {
        updateState(CANNED_MESSAGE_RUN_STATE_ACTION_UP);
        handled = true;
    } else if (isDown && messagesCount > 0) {
        updateState(CANNED_MESSAGE_RUN_STATE_ACTION_DOWN);
        handled = true;
    } else if (isSelect) {
        const char *current = messages[currentMessageIndex];

        // [Select Destination] triggers destination selection UI
        if (strcmp(current, "[Select Destination]") == 0) {
            returnToCannedList = true;
            updateState(CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION, true);
            destIndex = 0;
            scrollIndex = 0;
            updateDestinationSelectionList(); // Make sure list is fresh
            screen->forceDisplay();
            return true;
        }

        // [Exit] returns to the main/inactive screen
        if (strcmp(current, "[Exit]") == 0) {
            // Set runState to inactive so we return to main UI
            updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
            currentMessageIndex = -1;

            // Notify UI to regenerate frame set and redraw
            UIFrameEvent e;
            e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
            notifyObservers(&e);
            screen->forceDisplay();
            return true;
        }

        // [Free Text] triggers the free text input (virtual keyboard)
        if (strcmp(current, "[-- Free Text --]") == 0) {
#if defined(USE_VIRTUAL_KEYBOARD)
            updateState(CANNED_MESSAGE_RUN_STATE_FREETEXT, true);
            UIFrameEvent e;
            e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
            notifyObservers(&e);
            return true;
#else
            if (showOnScreenKeyboard())
                return true;
#endif
        }

        // Normal canned message selection
        if (runState == CANNED_MESSAGE_RUN_STATE_INACTIVE || runState == CANNED_MESSAGE_RUN_STATE_DISABLED) {
        } else {
#if CANNED_MESSAGE_ADD_CONFIRMATION
            const int savedIndex = currentMessageIndex;
            graphics::menuHandler::showConfirmationBanner("Send message?", [this, savedIndex]() {
                this->currentMessageIndex = savedIndex;
                this->payload = this->runState;
                this->updateState(CANNED_MESSAGE_RUN_STATE_ACTION_SELECT);
                this->setIntervalFromNow(0);
            });
#else
            payload = runState;
            updateState(CANNED_MESSAGE_RUN_STATE_ACTION_SELECT);
#endif
            // Do not immediately set runState; wait for confirmation
            handled = true;
        }
    }

    if (handled) {
        requestFocus();
        if (runState == CANNED_MESSAGE_RUN_STATE_ACTION_SELECT)
            setIntervalFromNow(0);
        else
            runOnce();
    }

    return handled;
}
bool CannedMessageModule::handleFreeTextInput(const InputEvent *event)
{
    // Always process only if in FREETEXT mode
    if (runState != CANNED_MESSAGE_RUN_STATE_FREETEXT)
        return false;

#if defined(USE_VIRTUAL_KEYBOARD)
    // Cancel (dismiss freetext screen)
    if (event->inputEvent == INPUT_BROKER_LEFT) {
        updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
        freetext = "";
        cursor = 0;
        payload = 0;
        currentMessageIndex = -1;

        // Notify UI that we want to redraw/close this screen
        UIFrameEvent e;
        e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        notifyObservers(&e);
        screen->forceDisplay();
        return true;
    }
    // Touch input (virtual keyboard) handling
    // Only handle if touch coordinates present (CardKB won't set these)
    if (event->touchX != 0 || event->touchY != 0) {
        String keyTapped = keyForCoordinates(event->touchX, event->touchY);
        bool valid = false;

        if (keyTapped == "⇧") {
            highlight = -1;
            payload = 0x00;
            shift = !shift;
            valid = true;
        } else if (keyTapped == "⌫") {
#ifndef RAK14014
            highlight = keyTapped[0];
#endif
            payload = 0x08;
            shift = false;
            valid = true;
        } else if (keyTapped == "123" || keyTapped == "ABC") {
            highlight = -1;
            payload = 0x00;
            charSet = (charSet == 0 ? 1 : 0);
            valid = true;
        } else if (keyTapped == " ") {
#ifndef RAK14014
            highlight = keyTapped[0];
#endif
            payload = keyTapped[0];
            shift = false;
            valid = true;
        }
        // Touch enter/submit
        else if (keyTapped == "↵") {
            updateState(CANNED_MESSAGE_RUN_STATE_ACTION_SELECT); // Send the message!
            payload = CANNED_MESSAGE_RUN_STATE_FREETEXT;
            currentMessageIndex = -1;
            shift = false;
            valid = true;
        } else if (!(keyTapped == "")) {
#ifndef RAK14014
            highlight = keyTapped[0];
#endif
            payload = shift ? keyTapped[0] : std::tolower(keyTapped[0]);
            shift = false;
            valid = true;
        }

        if (valid) {
            lastTouchMillis = millis();
            runOnce();
            payload = 0;
            return true; // STOP: We handled a VKB touch
        }
    }
#endif // USE_VIRTUAL_KEYBOARD

    // All hardware keys fall through to here (CardKB, physical, etc.)

    if (handleInputModeKey(event) || handleHangulInput(event) || handleStrokeInput(event) || handleCyrillicInput(event))
        return true;

    if (event->kbchar == INPUT_BROKER_MSG_EMOTE_LIST) {
        if (graphics::numEmotes > 0) { // no picker on EXCLUDE_EMOJI builds (empty emotes[])
            updateState(CANNED_MESSAGE_RUN_STATE_EMOTE_PICKER);
            screen->forceDisplay();
        }
        return true;
    }
#if HAS_TOUCHSCREEN && !defined(USE_VIRTUAL_KEYBOARD)
    // Tap in the text: move the cursor to the tapped character. Long press still sends.
    if (event->inputEvent == INPUT_BROKER_USER_PRESS && event->source && strcmp(event->source, "touchscreen1") == 0 && screen) {
        cursor = freetextIndexAt(screen->getDisplayDevice(), event->touchX, event->touchY);
        lastTouchMillis = millis();
        requestFocus();
        UIFrameEvent e;
        e.action = UIFrameEvent::Action::REDRAW_ONLY;
        notifyObservers(&e);
        return true;
    }
#endif

    // Confirm select (Enter)
    bool isSelect = isSelectEvent(event);
    if (isSelect) {
        LOG_TRACE("[SELECT] handleFreeTextInput: runState=%d, dest=0x%08x, channel=%d, freetext='%s'", (int)runState, dest,
                  channel, freetext.c_str());
        if (dest == 0)
            dest = NODENUM_BROADCAST;
        // Defensive: If channel isn't valid, pick the first available channel
        if (channel >= channels.getNumChannels())
            channel = 0;

        payload = CANNED_MESSAGE_RUN_STATE_FREETEXT;
        currentMessageIndex = -1;
        updateState(CANNED_MESSAGE_RUN_STATE_ACTION_SELECT);
        lastTouchMillis = millis();
        runOnce();
        return true;
    }

    // Delete the word before the cursor (a held Backspace); consumed even when empty, so a long hold can't close the editor
    if (event->kbchar == INPUT_BROKER_MSG_DELETE_WORD) {
        if (this->freetext.length() > 0) {
            payload = INPUT_BROKER_MSG_DELETE_WORD;
            lastTouchMillis = millis();
            requestFocus();
            runOnce();
        }
        return true;
    }

    // Backspace
    if (event->inputEvent == INPUT_BROKER_BACK && this->freetext.length() > 0) {
        payload = 0x08;
        lastTouchMillis = millis();
        requestFocus();
        runOnce();
        return true;
    }

    // Move cursor left
    if (event->inputEvent == INPUT_BROKER_LEFT) {
        payload = INPUT_BROKER_LEFT;
        lastTouchMillis = millis();
        requestFocus();
        runOnce();
        return true;
    }
    // Move cursor right
    if (event->inputEvent == INPUT_BROKER_RIGHT) {
        payload = INPUT_BROKER_RIGHT;
        lastTouchMillis = millis();
        requestFocus();
        runOnce();
        return true;
    }

    // Cancel (dismiss freetext screen)
    if (event->inputEvent == INPUT_BROKER_CANCEL || event->inputEvent == INPUT_BROKER_ALT_LONG ||
        (event->inputEvent == INPUT_BROKER_BACK && this->freetext.length() == 0)) {
        updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
        freetext = "";
        cursor = 0;
        payload = 0;
        currentMessageIndex = -1;

        // Notify UI that we want to redraw/close this screen
        UIFrameEvent e;
        e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        notifyObservers(&e);
        screen->forceDisplay();
        return true;
    }

    // Tab (switch destination)
    if (event->kbchar == INPUT_BROKER_MSG_TAB) {
        return handleTabSwitch(event); // Reuse tab logic
    }

    // Printable ASCII (add char to draft)
    if (event->kbchar >= 32 && event->kbchar <= 126) {
        payload = event->kbchar;
        lastTouchMillis = millis();
        runOnce();
        return true;
    }

    return false;
}

void CannedMessageModule::freetextChanged()
{
    lastTouchMillis = millis();
    requestFocus();
    UIFrameEvent e;
    e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
    notifyObservers(&e);
}

// Alt+Space: the compose screen goes from letters to strokes, then to 한, then to Кир, then back to letters, each mode
// only when what it needs is installed (a stroke dictionary; a font pack with Hangul; a font with Cyrillic)
bool CannedMessageModule::handleInputModeKey(const InputEvent *event)
{
#if HAS_STROKE_INPUT || HAS_HANGUL_INPUT || HAS_CYRILLIC_INPUT
    if (event->kbchar != INPUT_BROKER_MSG_STROKE_MODE)
        return false;
    enum { LETTERS, STROKES, HANGUL, CYRILLIC, MODES };
    bool available[MODES] = {true, false, false, false};
    String missing;
#if HAS_STROKE_INPUT
    available[STROKES] = graphics::StrokeInput::available();
    graphics::StrokeInput::reset();
    missing += "stroke dictionary";
#endif
#if HAS_HANGUL_INPUT
    available[HANGUL] = graphics::FontPacks::hasGlyph(0xAC00) && graphics::FontPacks::hasGlyph(0x3131); // 가, ㄱ
    hangulCommit();
    missing += missing.length() ? ", Hangul" : "Hangul";
#endif
#if HAS_CYRILLIC_INPUT
    available[CYRILLIC] = graphics::FontPacks::canDraw(0x0436) && graphics::FontPacks::canDraw(0x0416); // ж, Ж
    cyrillicPrefix = false;
    missing += missing.length() ? ", Cyrillic" : "Cyrillic";
#endif
    const int current = strokeMode ? STROKES : hangulMode ? HANGUL : cyrillicMode ? CYRILLIC : LETTERS;
    int next = LETTERS;
    for (int i = 1; i < MODES; i++) {
        const int mode = (current + i) % MODES;
        if (available[mode]) {
            next = mode;
            break;
        }
    }
#if HAS_STROKE_INPUT
    strokeMode = next == STROKES;
#endif
#if HAS_HANGUL_INPUT
    hangulMode = next == HANGUL;
#endif
#if HAS_CYRILLIC_INPUT
    cyrillicMode = next == CYRILLIC;
#endif
    if (current == LETTERS && next == LETTERS) {
        missing = "No input mode: " + missing;
        LOG_INFO("Input modes: %s", missing.c_str());
        if (screen)
            screen->showSimpleBanner(missing.c_str(), 2000);
    }
    freetextChanged();
    return true;
#else
    (void)event;
    return false;
#endif
}

// Cyrillic input (Russian, Ukrainian), in Кир mode (Alt+Space, handleInputModeKey): the letter keys type the ЙЦУКЕН
// layout's letters (Q W E R ... й ц у к ...; with Shift, capitals). The letters a Russian PC has beside them, and the
// Ukrainian ones, come after the mic key: mic, then H J E B U O M I Y R G for х ж э б ю ё ъ і ї є ґ (a hint shows
// while it waits). Digits, punctuation and space type as usual
bool CannedMessageModule::handleCyrillicInput(const InputEvent *event)
{
#if HAS_CYRILLIC_INPUT
    if (!cyrillicMode)
        return false;
    if (event->inputEvent == INPUT_BROKER_ANYKEY && event->kbchar != 0) {
        if (event->kbchar == INPUT_BROKER_MSG_MIC) {
            cyrillicPrefix = !cyrillicPrefix; // mic twice: never mind
            freetextChanged();
            return true;
        }
        const char c = static_cast<char>(event->kbchar);
        uint32_t cp = 0;
        if (cyrillicPrefix) {
            // A key with no letter after mic types its own, as if mic hadn't been pressed
            cyrillicPrefix = false;
            cp = cy_from_prefixed(c);
            freetextChanged();
        }
        if (!cp)
            cp = cy_from_qwerty(c);
        if (!cp)
            return false;
        insertFreetext(String(WaypointUtils::utf8FromCodepoint(cp).c_str()));
        freetextChanged();
        return true;
    }
    if (cyrillicPrefix && event->inputEvent == INPUT_BROKER_CANCEL) {
        cyrillicPrefix = false;
        freetextChanged();
        return true;
    }
    return false;
#else
    (void)event;
    return false;
#endif
}

// The input mode at the bottom of the compose screen; above it, after mic, the letters it gives
void CannedMessageModule::drawCyrillicInput(OLEDDisplay *display, int16_t x, int16_t y)
{
#if HAS_CYRILLIC_INPUT
    if (!cyrillicMode)
        return;
    const int lineH = FONT_HEIGHT_SMALL;
    const int16_t modeY = y + display->getHeight() - lineH - 1;
    const int16_t topY = cyrillicPrefix ? modeY - lineH - 1 : modeY;
    display->setColor(BLACK);
    display->fillRect(x, topY - 2, display->getWidth(), y + display->getHeight() - (topY - 2));
    display->setColor(WHITE);
    display->drawHorizontalLine(x, topY - 2, display->getWidth());
    if (cyrillicPrefix)
        graphics::UIRenderer::drawStringWithEmotes(display, x + BASEUI_BODY_LR_MARGIN, topY, cy_prefix_hint(), lineH, 1, false);
    graphics::UIRenderer::drawStringWithEmotes(display, x + BASEUI_BODY_LR_MARGIN, modeY, cyrillicPrefix ? "Кир  mic +" : "Кир",
                                               lineH, 1, false);
#else
    (void)display;
    (void)x;
    (void)y;
#endif
}

// Stroke input (五笔画), in stroke mode (Alt+Space, handleInputModeKey): W E R S D (printed 1 to 5) type 横 竖 撇 点 折
// and A (printed *) any stroke; the candidates show at the bottom of the screen. Space or Enter takes the first, Sym + 1
// to 9 the others, Z/X or Alt + left/right page (the T-Deck Pro's keyboard has no arrows), backspace removes a stroke, a
// held backspace or Esc all of them. With no strokes typed, keys other than the stroke keys type as usual (digits,
// punctuation, space)
bool CannedMessageModule::handleStrokeInput(const InputEvent *event)
{
#if HAS_STROKE_INPUT
    namespace SI = graphics::StrokeInput;
    if (!strokeMode)
        return false;

    const bool composing = SI::strokeCount() > 0;
    if (composing && event->kbchar == INPUT_BROKER_MSG_DELETE_WORD) {
        SI::reset(); // a held Backspace deletes the character being typed, strokes and all
        freetextChanged();
        return true;
    }
    if (event->inputEvent == INPUT_BROKER_ANYKEY && event->kbchar != 0) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(event->kbchar)));
        uint8_t stroke = 0;
        switch (c) {
        case 'w':
            stroke = 1; // 横
            break;
        case 'e':
            stroke = 2; // 竖
            break;
        case 'r':
            stroke = 3; // 撇
            break;
        case 's':
            stroke = 4; // 点
            break;
        case 'd':
            stroke = 5; // 折
            break;
        case 'a':
            stroke = SI::kAnyStroke;
            break;
        default:
            break;
        }
        if (stroke) {
            SI::addStroke(stroke);
            freetextChanged();
            return true;
        }
        if (composing && c >= '1' && c <= '9') {
            pickStrokeCandidate(c - '1');
            return true;
        }
        if (composing && c == ' ') {
            pickStrokeCandidate(0);
            return true;
        }
        if (composing && (c == 'z' || c == 'x')) {
            if (c == 'z')
                SI::prevPage();
            else
                SI::nextPage();
            freetextChanged();
            return true;
        }
        if (composing || (c >= 'a' && c <= 'z'))
            return true; // the other letters type nothing in stroke mode
        return false;    // digits, punctuation, space: typed as usual
    }
    if (!composing)
        return false;
    if (event->inputEvent == INPUT_BROKER_BACK) {
        SI::removeStroke();
    } else if (event->inputEvent == INPUT_BROKER_LEFT) {
        SI::prevPage();
    } else if (event->inputEvent == INPUT_BROKER_RIGHT) {
        SI::nextPage();
    } else if (event->inputEvent == INPUT_BROKER_CANCEL) {
        SI::reset();
    } else if (isSelectEvent(event)) {
        pickStrokeCandidate(0);
        return true;
    } else {
        return false;
    }
    freetextChanged();
    return true;
#else
    (void)event;
    return false;
#endif
}

// Korean input (나랏글), in 한 mode (Alt+Space, handleInputModeKey): the keys printed with a phone keypad's digits type its
// 나랏글 keys: W E R (1 2 3) ㄱ ㄴ ㅏㅓ, S D F (4 5 6) ㄹ ㅁ ㅗㅜ, Z X C (7 8 9) ㅅ ㅇ ㅣ, A (*) 획추가, mic (0) ㅡ, Q (#)
// 쌍자음. The syllable being composed stands at the cursor; space, punctuation, Enter and the cursor keys finish it, backspace
// removes its last letter (a held one the whole word) and Esc drops it. The other letters type nothing
bool CannedMessageModule::handleHangulInput(const InputEvent *event)
{
#if HAS_HANGUL_INPUT
    if (!hangulMode)
        return false;
    // The text changed elsewhere (sent, cleared): nothing is being composed any more
    if (hangulShown.length() > 0 &&
        (cursor < hangulShown.length() || freetext.substring(cursor - hangulShown.length(), cursor) != hangulShown))
        hangulCommit();

    if (event->kbchar == INPUT_BROKER_MSG_DELETE_WORD) {
        hangulCommit(); // a held Backspace deletes the word, the syllable being composed with it
        return false;
    }
    if (event->inputEvent == INPUT_BROKER_ANYKEY && event->kbchar != 0) {
        if (event->kbchar == INPUT_BROKER_MSG_MIC)
            return hangulKey(HG_KEY_EU);
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(event->kbchar)));
        static const char kKeys[] = "wersdfzxca"; // HG_KEY_G ... HG_KEY_STROKE
        const char *at = c ? strchr(kKeys, c) : nullptr;
        if (at)
            return hangulKey(static_cast<hg_key>(at - kKeys));
        if (c == 'q')
            return hangulKey(HG_KEY_DOUBLE);
        if (c >= 'a' && c <= 'z')
            return true; // the other letters type nothing in Korean
        hangulCommit();  // space, digits, punctuation: typed as usual after the syllable
        return false;
    }
    if (!hg_composing_any(&hangul))
        return false;
    if (event->inputEvent == INPUT_BROKER_BACK) {
        if (hg_backspace(&hangul) == HG_BACKSPACE_REJOINED) {
            // The syllable before the one shown is composed again (그루 → 글): it leaves the finished text
            const unsigned int shownStart = cursor - hangulShown.length();
            const unsigned int prevStart = utf8PrevBoundary(freetext.c_str(), freetext.length(), shownStart);
            freetext.remove(prevStart, shownStart - prevStart);
            cursor -= shownStart - prevStart;
        }
        hangulShow("");
        return true;
    }
    if (event->inputEvent == INPUT_BROKER_CANCEL) {
        hg_init(&hangul);
        hangulShow("");
        return true;
    }
    hangulCommit(); // Enter, the cursor keys...: as usual, after the syllable
    return false;
#else
    (void)event;
    return false;
#endif
}

bool CannedMessageModule::hangulKey(hg_key key)
{
#if HAS_HANGUL_INPUT
    // Room for what a key may finish and what stays composed (3 bytes each); otherwise the key does nothing
    if (freetext.length() - hangulShown.length() + 3 * (HG_MAX_OUT + 2) > maxFreetextBytes())
        return true;
    uint32_t out[HG_MAX_OUT];
    const int n = hg_press(&hangul, key, out);
    String done;
    for (int i = 0; i < n; i++)
        done += WaypointUtils::utf8FromCodepoint(out[i]).c_str();
    hangulShow(done);
#else
    (void)key;
#endif
    return true;
}

void CannedMessageModule::hangulShow(const String &done)
{
#if HAS_HANGUL_INPUT
    uint32_t cps[HG_MAX_OUT];
    const int n = hg_composing(&hangul, cps);
    String composing;
    for (int i = 0; i < n; i++)
        composing += WaypointUtils::utf8FromCodepoint(cps[i]).c_str();
    // In place of the syllable shown before
    const unsigned int shown = hangulShown.length();
    freetext.remove(cursor - shown, shown);
    cursor -= shown;
    hangulShown = insertFreetext(done + composing) ? composing : String();
    freetextChanged();
#else
    (void)done;
#endif
}

void CannedMessageModule::hangulCommit()
{
#if HAS_HANGUL_INPUT
    hg_init(&hangul);
    hangulShown = "";
#endif
}

// The input mode, at the bottom of the compose screen
void CannedMessageModule::drawHangulInput(OLEDDisplay *display, int16_t x, int16_t y)
{
#if HAS_HANGUL_INPUT
    if (!hangulMode)
        return;
    const int lineH = FONT_HEIGHT_SMALL;
    const int16_t lineY = y + display->getHeight() - lineH - 1;
    display->setColor(BLACK);
    display->fillRect(x, lineY - 2, display->getWidth(), y + display->getHeight() - (lineY - 2));
    display->setColor(WHITE);
    display->drawHorizontalLine(x, lineY - 2, display->getWidth());
    graphics::UIRenderer::drawStringWithEmotes(display, x + BASEUI_BODY_LR_MARGIN, lineY, "한", lineH, 1, false);
#else
    (void)display;
    (void)x;
    (void)y;
#endif
}

void CannedMessageModule::pickStrokeCandidate(int i)
{
#if HAS_STROKE_INPUT
    // Only when it fits: otherwise the strokes stay, and the user can delete text to make room
    uint32_t cp = graphics::StrokeInput::pageCandidate(i);
    if (cp && insertFreetext(String(WaypointUtils::utf8FromCodepoint(cp).c_str())))
        graphics::StrokeInput::pick(i);
    freetextChanged();
#else
    (void)i;
#endif
}

// The strokes typed so far and the candidates, at the bottom of the compose screen
void CannedMessageModule::drawStrokeInput(OLEDDisplay *display, int16_t x, int16_t y)
{
#if HAS_STROKE_INPUT
    if (!strokeMode)
        return;
    namespace SI = graphics::StrokeInput;
    static const char *const kStrokeGlyph[] = {"", "一", "丨", "丿", "丶", "乙", "*"};
    const int lineH = FONT_HEIGHT_SMALL;
    const int16_t candidateY = y + display->getHeight() - lineH - 1;
    const int16_t strokeY = candidateY - lineH - 1;
    const int16_t textX = x + BASEUI_BODY_LR_MARGIN;

    display->setColor(BLACK);
    display->fillRect(x, strokeY - 2, display->getWidth(), y + display->getHeight() - (strokeY - 2));
    display->setColor(WHITE);
    display->drawHorizontalLine(x, strokeY - 2, display->getWidth());

    std::string strokes = "筆 ";
    for (int i = 0; i < SI::strokeCount(); i++)
        strokes += kStrokeGlyph[SI::strokeAt(i) <= SI::kAnyStroke ? SI::strokeAt(i) : 0];
    graphics::UIRenderer::drawStringWithEmotes(display, textX, strokeY, strokes, lineH, 1, false);

    // The page, right-aligned on the stroke line: the candidates take the whole width of theirs
    if (SI::pageCount() > 1) {
        const std::string pageText = std::to_string(SI::page() + 1) + "/" + std::to_string(SI::pageCount());
        display->setTextAlignment(TEXT_ALIGN_LEFT);
        display->drawString(x + display->getWidth() - display->getStringWidth(pageText.c_str()) - BASEUI_BODY_LR_MARGIN, strokeY,
                            pageText.c_str());
    }

    std::string line;
    const int n = SI::pageCandidateCount();
    for (int i = 0; i < n; i++) {
        line += static_cast<char>('1' + i);
        line += WaypointUtils::utf8FromCodepoint(SI::pageCandidate(i));
    }
    if (n == 0 && SI::strokeCount() > 0)
        line = "-";
    graphics::UIRenderer::drawStringWithEmotes(display, textX, candidateY, line, lineH, 1, false);
#else
    (void)display;
    (void)x;
    (void)y;
#endif
}

int CannedMessageModule::handleEmotePickerInput(const InputEvent *event)
{
    int numEmotes = graphics::numEmotes;
    if (numEmotes == 0) { // EXCLUDE_EMOJI: emotes[] is empty, any index would read out of bounds
        updateState(CANNED_MESSAGE_RUN_STATE_FREETEXT, true);
        screen->forceDisplay();
        return 1;
    }

    // Override isDown and isSelect ONLY for emote picker behavior
    bool isUp = isUpEvent(event);
    bool isDown = isDownEvent(event);
    bool isSelect = isSelectEvent(event);
    if (runState == CANNED_MESSAGE_RUN_STATE_EMOTE_PICKER) {
        if (event->inputEvent == INPUT_BROKER_USER_PRESS) {
            isDown = true;
        } else if (event->inputEvent == INPUT_BROKER_SELECT) {
            isSelect = true;
        }
    }

    // Scroll emote list
    if (isUp && emotePickerIndex > 0) {
        emotePickerIndex--;
        screen->forceDisplay();
        return 1;
    }
    if (isDown && emotePickerIndex < numEmotes - 1) {
        emotePickerIndex++;
        screen->forceDisplay();
        return 1;
    }

    // Select emote: insert into freetext at cursor and return to freetext
    if (isSelect) {
        String label = graphics::emotes[emotePickerIndex].label;
        String emoteInsert = label; // Just the text label, e.g., ":thumbsup:"
        insertFreetext(emoteInsert);
        updateState(CANNED_MESSAGE_RUN_STATE_FREETEXT, true);
        screen->forceDisplay();
        return 1;
    }

    // Cancel returns to freetext
    if (event->inputEvent == INPUT_BROKER_CANCEL || event->inputEvent == INPUT_BROKER_ALT_LONG) {
        updateState(CANNED_MESSAGE_RUN_STATE_FREETEXT, true);
        screen->forceDisplay();
        return 1;
    }

    return 0;
}

void CannedMessageModule::sendText(NodeNum dest, ChannelIndex channel, const char *message, bool wantReplies)
{
    if (refusesDirectMessage(dest)) {
        if (screen)
            screen->showSimpleBanner(NO_DMS_BANNER, 2000);
        return;
    }

    lastDest = dest;
    lastChannel = channel;
    lastDestSet = true;

    meshtastic_MeshPacket *p = allocDataPacket();
    if (!p)
        return;
    p->to = dest;
    p->channel = channel;
    p->want_ack = true;
    p->decoded.dest = dest; // Mirror picker: NODENUM_BROADCAST or node->num

    if (sendsAsPki(dest)) {
        p->pki_encrypted = true;
        p->channel = 0; // force PKI
    }

    // What history records: all of the text, unless GeoChat had to cut it
    size_t textLen = strlen(message);

#if !MESHTASTIC_EXCLUDE_ATAK
    // GeoChat carries the text alone, so send_bell doesn't apply to it
    if (AtakPluginModule::sendsTextAsGeoChat()) {
        if (!AtakPluginModule::setGeoChatPayload(p, message, textLen, &textLen)) {
            packetPool.release(p);
            return;
        }
    } else
#endif
    {
        // Copy payload, never past its buffer
        size_t copyLen = textLen;
        if (copyLen > sizeof(p->decoded.payload.bytes))
            copyLen = sizeof(p->decoded.payload.bytes);
        p->decoded.payload.size = copyLen;
        memcpy(p->decoded.payload.bytes, message, p->decoded.payload.size);

        if (moduleConfig.canned_message.send_bell && p->decoded.payload.size + 1 < meshtastic_Constants_DATA_PAYLOAD_LEN) {
            p->decoded.payload.bytes[p->decoded.payload.size++] = 7;
            p->decoded.payload.bytes[p->decoded.payload.size] = '\0';
        }
    }

    // Track this packet’s request ID for matching ACKs. Only now: a failed build above must leave
    // the previous packet's ACK context whole.
    this->lastSentNode = dest;
    this->incoming = dest;
    this->lastRequestId = p->id;

    this->waitingForAck = true;

    // Send to mesh (PKI-encrypted if conditions above matched)
    service->sendToMesh(p, RX_SRC_LOCAL, true);

    // Show banner immediately
    if (screen) {
        graphics::BannerOverlayOptions opts;
        opts.message = "Sending...";
        opts.durationMs = 2000;
        screen->showOverlayBanner(opts);
    }

    // Save outgoing message
    StoredMessage sm;

    // Always use our local time, consistent with other paths
    uint32_t nowSecs = getValidTime(RTCQuality::RTCQualityDevice, true);
    sm.timestamp = (nowSecs > 0) ? nowSecs : millis() / 1000;
    sm.isBootRelative = (nowSecs == 0);

    sm.sender = nodeDB->getNodeNum(); // us
    sm.channelIndex = channel;
    size_t len = std::min(textLen, (size_t)(MAX_MESSAGE_SIZE - 1));
    sm.textOffset = MessageStore::storeText(message, len);
    sm.textLength = len;

    // Classify broadcast vs DM
    if (dest == NODENUM_BROADCAST) {
        sm.dest = NODENUM_BROADCAST;
        sm.type = MessageType::BROADCAST;
    } else {
        sm.dest = dest;
        sm.type = MessageType::DM_TO_US;
        // Only add as favorite if our role is not router-like (ROUTER, ROUTER_LATE, CLIENT_BASE)
        if (config.device.role != meshtastic_Config_DeviceConfig_Role_ROUTER &&
            config.device.role != meshtastic_Config_DeviceConfig_Role_ROUTER_LATE &&
            config.device.role != meshtastic_Config_DeviceConfig_Role_CLIENT_BASE) {
            LOG_INFO("Proactively adding 0x%08x as favorite node", dest);
            nodeDB->set_favorite(true, dest);
        } else {
            LOG_DEBUG("Not favoriting node 0x%08x: router-like role", dest);
        }
    }
    sm.ackStatus = AckStatus::NONE;

    messageStore.addLiveMessage(std::move(sm));

    // Auto-switch thread view on outgoing message
    if (sm.type == MessageType::BROADCAST) {
        graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::CHANNEL, sm.channelIndex);
    } else {
        graphics::MessageRenderer::setThreadMode(graphics::MessageRenderer::ThreadMode::DIRECT, -1, sm.dest);
    }

    playComboTune();

    this->updateState(CANNED_MESSAGE_RUN_STATE_SENDING_ACTIVE);
    this->payload = wantReplies ? 1 : 0;

    // Tell Screen to switch to TextMessage frame via UIFrameEvent
    UIFrameEvent e;
    e.action = UIFrameEvent::Action::SWITCH_TO_TEXTMESSAGE;
    notifyObservers(&e);
}

int32_t CannedMessageModule::runOnce()
{
    if (this->pendingDmRefusal) {
        this->pendingDmRefusal = false;
        if (screen)
            screen->showSimpleBanner(NO_DMS_BANNER, 2000);
    }

    // A menu asked to compose freetext on the on-screen keyboard; the menu banner is gone
    // by now, so it is safe to bring the keyboard up.
    if (this->pendingOskLaunch) {
        this->pendingOskLaunch = false;
        if (showOnScreenKeyboard())
            return INT32_MAX; // the text input callback drives everything from here
    }

    if (this->runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION && needsUpdate) {
        updateDestinationSelectionList();
        needsUpdate = false;
    }

    // If we're in node selection, do nothing except keep alive
    if (this->runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION) {
        return INACTIVATE_AFTER_MS;
    }

    // Normal module disable/idle handling
    if ((this->runState == CANNED_MESSAGE_RUN_STATE_DISABLED) || (this->runState == CANNED_MESSAGE_RUN_STATE_INACTIVE)) {
        // Clean up virtual keyboard if needed when going inactive
        if (graphics::NotificationRenderer::virtualKeyboard && graphics::NotificationRenderer::textInputCallback == nullptr) {
            LOG_INFO("Performing delayed virtual keyboard cleanup");
            graphics::OnScreenKeyboardModule::instance().stop(false);
        }

        return INT32_MAX;
    }

    // Handle delayed virtual keyboard message sending
    if (this->runState == CANNED_MESSAGE_RUN_STATE_SENDING_ACTIVE && this->payload == CANNED_MESSAGE_RUN_STATE_FREETEXT) {
        // Virtual keyboard message sending case - text was not empty
        if (this->freetext.length() > 0) {
            LOG_INFO("Delayed vkbd send: '%s'", this->freetext.c_str());
            sendText(this->dest, this->channel, this->freetext.c_str(), true);

            // Clean up virtual keyboard after sending
            if (graphics::NotificationRenderer::virtualKeyboard) {
                LOG_INFO("Vkbd cleanup after send");
                graphics::OnScreenKeyboardModule::instance().stop(false);
                graphics::NotificationRenderer::resetBanner();
            }

            // Clear payload to indicate virtual keyboard processing is complete
            // But keep SENDING_ACTIVE state to show "Sending..." screen for 2 seconds
            this->payload = 0;
        } else {
            // Empty message, just go inactive
            LOG_INFO("Empty freetext, back to inactive");
            this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
        }

        UIFrameEvent e;
        e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        this->currentMessageIndex = -1;
        this->freetext = "";
        this->cursor = 0;
        this->notifyObservers(&e);
        return 2000;
    }

    UIFrameEvent e;
    if ((this->runState == CANNED_MESSAGE_RUN_STATE_SENDING_ACTIVE && this->payload != 0 &&
         this->payload != CANNED_MESSAGE_RUN_STATE_FREETEXT) ||
        (this->runState == CANNED_MESSAGE_RUN_STATE_ACK_NACK_RECEIVED) ||
        (this->runState == CANNED_MESSAGE_RUN_STATE_MESSAGE_SELECTION)) {
        this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
        e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        this->currentMessageIndex = -1;
        this->freetext = "";
        this->cursor = 0;
        this->notifyObservers(&e);
    }
    // Handle SENDING_ACTIVE state transition after virtual keyboard message
    else if (this->runState == CANNED_MESSAGE_RUN_STATE_SENDING_ACTIVE && this->payload == 0) {
        this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
        this->currentMessageIndex = -1;
        this->freetext = "";
        this->cursor = 0;
        return INT32_MAX;
    } else if (((this->runState == CANNED_MESSAGE_RUN_STATE_ACTIVE) || (this->runState == CANNED_MESSAGE_RUN_STATE_FREETEXT)) &&
               !Throttle::isWithinTimespanMs(this->lastTouchMillis, INACTIVATE_AFTER_MS)) {
        // Reset module on inactivity
        e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        this->currentMessageIndex = -1;
        this->freetext = "";
        this->cursor = 0;
        this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);

        // Clean up virtual keyboard if it exists during timeout
        if (graphics::NotificationRenderer::virtualKeyboard) {
            LOG_INFO("Vkbd cleanup on timeout");
            graphics::OnScreenKeyboardModule::instance().stop(false);
            graphics::NotificationRenderer::resetBanner();
        }

        this->notifyObservers(&e);
    } else if (this->runState == CANNED_MESSAGE_RUN_STATE_ACTION_SELECT) {
        if (this->payload == 0) {
            // [Exit] button pressed - return to inactive state
            LOG_INFO("Exit action, back to inactive");
            this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
        } else if (this->payload == CANNED_MESSAGE_RUN_STATE_FREETEXT) {
            if (this->freetext.length() > 0) {
                sendText(this->dest, this->channel, this->freetext.c_str(), true);

                // Clean up state but *don’t* deactivate yet
                this->currentMessageIndex = -1;
                this->freetext = "";
                this->cursor = 0;

                // Tell Screen to jump straight to the TextMessage frame
                e.action = UIFrameEvent::Action::SWITCH_TO_TEXTMESSAGE;
                this->notifyObservers(&e);

                // Now deactivate this module
                this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);

                return INT32_MAX; // don't fall back into canned list
            } else {
                this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
            }
        } else {
            if (strcmp(this->messages[this->currentMessageIndex], "[Select Destination]") == 0) {
                this->updateState(CANNED_MESSAGE_RUN_STATE_ACTIVE);
                return INT32_MAX;
            }
            if ((this->messagesCount > this->currentMessageIndex) && (strlen(this->messages[this->currentMessageIndex]) > 0)) {
                if (strcmp(this->messages[this->currentMessageIndex], "~") == 0) {
                    return INT32_MAX;
                } else {
                    sendText(this->dest, this->channel, this->messages[this->currentMessageIndex], true);

                    // Clean up state
                    this->currentMessageIndex = -1;
                    this->freetext = "";
                    this->cursor = 0;

                    // Tell Screen to jump straight to the TextMessage frame
                    e.action = UIFrameEvent::Action::SWITCH_TO_TEXTMESSAGE;
                    this->notifyObservers(&e);

                    // Now deactivate this module
                    this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);

                    return INT32_MAX; // don't fall back into canned list
                }
            } else {
                this->updateState(CANNED_MESSAGE_RUN_STATE_INACTIVE);
            }
        }
        // fallback clean-up if nothing above returned
        this->currentMessageIndex = -1;
        this->freetext = "";
        this->cursor = 0;

        e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        this->notifyObservers(&e);

        // Immediately stop, don't linger on canned screen
        return INT32_MAX;
    }
    // Highlight [Select Destination] initially when entering the message list
    else if ((this->runState != CANNED_MESSAGE_RUN_STATE_FREETEXT) && (this->currentMessageIndex == -1)) {
        // Only auto-highlight [Select Destination] if we’re ACTIVELY browsing,
        // not when coming back from a sent message.
        if (this->runState == CANNED_MESSAGE_RUN_STATE_ACTIVE) {
            int selectDestination = 0;
            for (int i = 0; i < this->messagesCount; ++i) {
                if (strcmp(this->messages[i], "[Select Destination]") == 0) {
                    selectDestination = i;
                    break;
                }
            }
            this->currentMessageIndex = selectDestination;
            e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        }
    } else if (this->runState == CANNED_MESSAGE_RUN_STATE_ACTION_UP) {
        if (this->messagesCount > 0) {
            this->currentMessageIndex = getPrevIndex();
            this->freetext = "";
            this->cursor = 0;
            this->updateState(CANNED_MESSAGE_RUN_STATE_ACTIVE);
        }
    } else if (this->runState == CANNED_MESSAGE_RUN_STATE_ACTION_DOWN) {
        if (this->messagesCount > 0) {
            this->currentMessageIndex = this->getNextIndex();
            this->freetext = "";
            this->cursor = 0;
            this->updateState(CANNED_MESSAGE_RUN_STATE_ACTIVE);
        }
    } else if (this->runState == CANNED_MESSAGE_RUN_STATE_FREETEXT || this->runState == CANNED_MESSAGE_RUN_STATE_ACTIVE) {
        switch (this->payload) {
        case INPUT_BROKER_LEFT:
            if (this->runState == CANNED_MESSAGE_RUN_STATE_FREETEXT && this->cursor > 0) {
                this->cursor = prevTokenBoundary(this->freetext, this->cursor);
            }
            break;
        case INPUT_BROKER_RIGHT:
            if (this->runState == CANNED_MESSAGE_RUN_STATE_FREETEXT && this->cursor < this->freetext.length()) {
                this->cursor = nextTokenBoundaryAfter(this->freetext, this->cursor);
            }
            break;
        default:
            break;
        }
        if (this->runState == CANNED_MESSAGE_RUN_STATE_FREETEXT) {
            e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
            switch (this->payload) {
            case 0x08: // backspace
                if (this->freetext.length() > 0) {
                    if (this->cursor > 0) {
                        const unsigned int start = prevTokenBoundary(this->freetext, this->cursor);
                        this->freetext = this->freetext.substring(0, start) + this->freetext.substring(this->cursor);
                        this->cursor = start;
                    }
                } else {
                }
                break;
            case INPUT_BROKER_MSG_DELETE_WORD: {
                // Back over any spaces, then over the word before them
                unsigned int start = this->cursor;
                while (start > 0 && this->freetext[start - 1] == ' ')
                    start--;
                while (start > 0 && this->freetext[start - 1] != ' ')
                    start--;
                this->freetext = this->freetext.substring(0, start) + this->freetext.substring(this->cursor);
                this->cursor = start;
                break;
            }
            case INPUT_BROKER_MSG_TAB: // Tab key: handled by input handler
                return 0;
            case INPUT_BROKER_LEFT:
            case INPUT_BROKER_RIGHT:
                break;
            default:
                // Only insert ASCII printable characters (32-126)
                if (this->payload >= 32 && this->payload <= 126) {
                    requestFocus();
                    insertFreetext(String((char)this->payload));
                }
                break;
            }
        }
        this->lastTouchMillis = millis();
        this->notifyObservers(&e);
        return INACTIVATE_AFTER_MS;
    }

    if (this->runState == CANNED_MESSAGE_RUN_STATE_ACTIVE) {
        this->lastTouchMillis = millis();
        this->notifyObservers(&e);
        return INACTIVATE_AFTER_MS;
    }
    return INT32_MAX;
}

const char *CannedMessageModule::getCurrentMessage()
{
    return this->messages[this->currentMessageIndex];
}
const char *CannedMessageModule::getPrevMessage()
{
    return this->messages[this->getPrevIndex()];
}
const char *CannedMessageModule::getNextMessage()
{
    return this->messages[this->getNextIndex()];
}
const char *CannedMessageModule::getMessageByIndex(int index)
{
    return (index >= 0 && index < this->messagesCount) ? this->messages[index] : "";
}

const char *CannedMessageModule::getNodeName(NodeNum node)
{
    if (node == NODENUM_BROADCAST)
        return "Broadcast";

    meshtastic_NodeInfoLite *info = nodeDB->getMeshNode(node);
    if (nodeInfoLiteHasUser(info) && strlen(info->long_name) > 0) {
        return info->long_name;
    }

    static char fallback[12];
    snprintf(fallback, sizeof(fallback), "0x%08x", node);
    return fallback;
}

bool CannedMessageModule::shouldDraw()
{
    // Only allow drawing when we're in an interactive UI state.
    return (this->runState == CANNED_MESSAGE_RUN_STATE_ACTIVE || this->runState == CANNED_MESSAGE_RUN_STATE_FREETEXT ||
            this->runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION ||
            this->runState == CANNED_MESSAGE_RUN_STATE_EMOTE_PICKER);
}

int CannedMessageModule::getNextIndex()
{
    if (this->currentMessageIndex >= (this->messagesCount - 1)) {
        return 0;
    } else {
        return this->currentMessageIndex + 1;
    }
}

int CannedMessageModule::getPrevIndex()
{
    if (this->currentMessageIndex <= 0) {
        return this->messagesCount - 1;
    } else {
        return this->currentMessageIndex - 1;
    }
}

#if defined(USE_VIRTUAL_KEYBOARD)

String CannedMessageModule::keyForCoordinates(int x, int y)
{
    int outerSize = *(&this->keyboard[this->charSet] + 1) - this->keyboard[this->charSet];

    for (int8_t outerIndex = 0; outerIndex < outerSize; outerIndex++) {
        int innerSize = *(&this->keyboard[this->charSet][outerIndex] + 1) - this->keyboard[this->charSet][outerIndex];

        for (int8_t innerIndex = 0; innerIndex < innerSize; innerIndex++) {
            Letter letter = this->keyboard[this->charSet][outerIndex][innerIndex];

            if (x > letter.rectX && x < (letter.rectX + letter.rectWidth) && y > letter.rectY &&
                y < (letter.rectY + letter.rectHeight)) {
                return letter.character;
            }
        }
    }

    return "";
}

void CannedMessageModule::drawKeyboard(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    int outerSize = *(&this->keyboard[this->charSet] + 1) - this->keyboard[this->charSet];

    // Inset the key grid horizontally by the body L/R margin (keeps touch aligned since
    // keyForCoordinates() reads the same per-key rects stored below)
    int xOffset = BASEUI_BODY_LR_MARGIN;

    int yOffset = 56;

    display->setTextAlignment(TEXT_ALIGN_LEFT);

    display->setFont(FONT_SMALL);

    display->setColor(OLEDDISPLAY_COLOR::WHITE);

    // Free text being typed is the first row of text: inset by header margins
    display->drawStringMaxWidth(BASEUI_HEADER_LR_MARGIN, BASEUI_HEADER_MARGIN, display->getWidth() - 2 * BASEUI_HEADER_LR_MARGIN,
                                cannedMessageModule->drawWithCursor(cannedMessageModule->freetext, cannedMessageModule->cursor));

    display->setFont(FONT_MEDIUM);

    int cellHeight = round((display->height() - 64) / outerSize);

    int yCorrection = 8;

    for (int8_t outerIndex = 0; outerIndex < outerSize; outerIndex++) {
        yOffset += outerIndex > 0 ? cellHeight : 0;

        int innerSizeBound = *(&this->keyboard[this->charSet][outerIndex] + 1) - this->keyboard[this->charSet][outerIndex];

        int innerSize = 0;

        for (int8_t innerIndex = 0; innerIndex < innerSizeBound; innerIndex++) {
            if (this->keyboard[this->charSet][outerIndex][innerIndex].character != "") {
                innerSize++;
            }
        }

        int cellWidth = (display->width() - 2 * BASEUI_BODY_LR_MARGIN) / innerSize;

        for (int8_t innerIndex = 0; innerIndex < innerSize; innerIndex++) {
            xOffset += innerIndex > 0 ? cellWidth : 0;

            Letter letter = this->keyboard[this->charSet][outerIndex][innerIndex];

            Letter updatedLetter = {letter.character, letter.width, xOffset, yOffset, cellWidth, cellHeight};

#ifdef RAK14014 // Optimize the touch range of the virtual keyboard in the bottom row
            if (outerIndex == outerSize - 1) {
                updatedLetter.rectHeight = 240 - yOffset;
            }
#endif
            this->keyboard[this->charSet][outerIndex][innerIndex] = updatedLetter;

            float characterOffset = ((cellWidth / 2) - (letter.width / 2));

            if (letter.character == "⇧") {
                if (this->shift) {
                    display->fillRect(xOffset, yOffset, cellWidth, cellHeight);

                    display->setColor(OLEDDISPLAY_COLOR::BLACK);

                    drawShiftIcon(display, xOffset + characterOffset, yOffset + yCorrection + 5, 1.2);

                    display->setColor(OLEDDISPLAY_COLOR::WHITE);
                } else {
                    display->drawRect(xOffset, yOffset, cellWidth, cellHeight);

                    drawShiftIcon(display, xOffset + characterOffset, yOffset + yCorrection + 5, 1.2);
                }
            } else if (letter.character == "⌫") {
                if (this->highlight == letter.character[0]) {
                    display->fillRect(xOffset, yOffset, cellWidth, cellHeight);

                    display->setColor(OLEDDISPLAY_COLOR::BLACK);

                    drawBackspaceIcon(display, xOffset + characterOffset, yOffset + yCorrection + 5, 1.2);

                    display->setColor(OLEDDISPLAY_COLOR::WHITE);

                    setIntervalFromNow(0);
                } else {
                    display->drawRect(xOffset, yOffset, cellWidth, cellHeight);

                    drawBackspaceIcon(display, xOffset + characterOffset, yOffset + yCorrection + 5, 1.2);
                }
            } else if (letter.character == "↵") {
                display->drawRect(xOffset, yOffset, cellWidth, cellHeight);

                drawEnterIcon(display, xOffset + characterOffset, yOffset + yCorrection + 5, 1.7);
            } else {
                if (this->highlight == letter.character[0]) {
                    display->fillRect(xOffset, yOffset, cellWidth, cellHeight);

                    display->setColor(OLEDDISPLAY_COLOR::BLACK);

                    display->drawString(xOffset + characterOffset, yOffset + yCorrection,
                                        letter.character == " " ? "space" : letter.character);

                    display->setColor(OLEDDISPLAY_COLOR::WHITE);

                    setIntervalFromNow(0);
                } else {
                    display->drawRect(xOffset, yOffset, cellWidth, cellHeight);

                    display->drawString(xOffset + characterOffset, yOffset + yCorrection,
                                        letter.character == " " ? "space" : letter.character);
                }
            }
        }

        xOffset = BASEUI_BODY_LR_MARGIN;
    }

    this->highlight = 0x00;
}

void CannedMessageModule::drawShiftIcon(OLEDDisplay *display, int x, int y, float scale)
{
    PointStruct shiftIcon[10] = {{8, 0}, {15, 7}, {15, 8}, {12, 8}, {12, 12}, {4, 12}, {4, 8}, {1, 8}, {1, 7}, {8, 0}};

    int size = 10;

    for (int i = 0; i < size - 1; i++) {
        int x0 = x + (shiftIcon[i].x * scale);
        int y0 = y + (shiftIcon[i].y * scale);
        int x1 = x + (shiftIcon[i + 1].x * scale);
        int y1 = y + (shiftIcon[i + 1].y * scale);

        display->drawLine(x0, y0, x1, y1);
    }
}

void CannedMessageModule::drawBackspaceIcon(OLEDDisplay *display, int x, int y, float scale)
{
    PointStruct backspaceIcon[6] = {{0, 7}, {5, 2}, {15, 2}, {15, 12}, {5, 12}, {0, 7}};

    int size = 6;

    for (int i = 0; i < size - 1; i++) {
        int x0 = x + (backspaceIcon[i].x * scale);
        int y0 = y + (backspaceIcon[i].y * scale);
        int x1 = x + (backspaceIcon[i + 1].x * scale);
        int y1 = y + (backspaceIcon[i + 1].y * scale);

        display->drawLine(x0, y0, x1, y1);
    }

    PointStruct backspaceIconX[4] = {{7, 4}, {13, 10}, {7, 10}, {13, 4}};

    size = 4;

    for (int i = 0; i < size - 1; i++) {
        int x0 = x + (backspaceIconX[i].x * scale);
        int y0 = y + (backspaceIconX[i].y * scale);
        int x1 = x + (backspaceIconX[i + 1].x * scale);
        int y1 = y + (backspaceIconX[i + 1].y * scale);

        display->drawLine(x0, y0, x1, y1);
    }
}

void CannedMessageModule::drawEnterIcon(OLEDDisplay *display, int x, int y, float scale)
{
    PointStruct enterIcon[6] = {{0, 7}, {4, 3}, {4, 11}, {0, 7}, {15, 7}, {15, 0}};

    int size = 6;

    for (int i = 0; i < size - 1; i++) {
        int x0 = x + (enterIcon[i].x * scale);
        int y0 = y + (enterIcon[i].y * scale);
        int x1 = x + (enterIcon[i + 1].x * scale);
        int y1 = y + (enterIcon[i + 1].y * scale);

        display->drawLine(x0, y0, x1, y1);
    }
}

#endif

// Indicate to screen class that module is handling keyboard input specially (at certain times)
// This prevents the left & right keys being used for nav. between screen frames during text entry.
bool CannedMessageModule::interceptingKeyboardInput()
{
    switch (runState) {
    case CANNED_MESSAGE_RUN_STATE_DISABLED:
    case CANNED_MESSAGE_RUN_STATE_INACTIVE:
        return false;
    default:
        return true;
    }
}

// Draw the node/channel selection screen
void CannedMessageModule::drawDestinationSelectionScreen(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    requestFocus();
    display->setColor(WHITE); // Always draw cleanly
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);

    // Header (first row): pushed down by the header margin; centered, so no L/R inset needed
    int titleY = 2 + BASEUI_HEADER_MARGIN;
    String titleText = "Select Destination";
    titleText += searchQuery.length() > 0 ? " [" + searchQuery + "]" : " [ ]";
    display->setTextAlignment(TEXT_ALIGN_CENTER);
    display->drawString(display->getWidth() / 2, titleY, titleText);
    display->setTextAlignment(TEXT_ALIGN_LEFT);

    // List Items
    int rowYOffset = titleY + (FONT_HEIGHT_SMALL - 4);
    int numActiveChannels = this->activeChannelIndices.size();
    int totalEntries = numActiveChannels + this->filteredNodes.size();
    int columns = 1;
    this->visibleRows = (display->getHeight() - (titleY + FONT_HEIGHT_SMALL)) / (FONT_HEIGHT_SMALL - 4);
    if (this->visibleRows < 1)
        this->visibleRows = 1;

    // Clamp scrolling
    if (scrollIndex > totalEntries / columns)
        scrollIndex = totalEntries / columns;
    if (scrollIndex < 0)
        scrollIndex = 0;

    for (int row = 0; row < visibleRows; row++) {
        int itemIndex = scrollIndex + row;
        if (itemIndex >= totalEntries)
            break;

        int xOffset = 0;
        int yOffset = row * (FONT_HEIGHT_SMALL - 4) + rowYOffset;
        std::string entryText;

        // Draw Channels First
        if (itemIndex < numActiveChannels) {
            uint8_t channelIndex = this->activeChannelIndices[itemIndex];
            const char *channelName = channels.getName(channelIndex);
            entryText = std::string("#") + (channelName ? channelName : "?");
        }
        // Then Draw Nodes
        else {
            int nodeIndex = itemIndex - numActiveChannels;
            if (nodeIndex >= 0 && nodeIndex < static_cast<int>(this->filteredNodes.size())) {
                meshtastic_NodeInfoLite *node = this->filteredNodes[nodeIndex].node;
                if (node) {
                    if (display->getWidth() <= 64) {
                        entryText = node->short_name;
                    } else if (node->long_name[0]) {
                        entryText = node->long_name;
                    } else {
                        entryText = node->short_name;
                    }
                }

                int availWidth = display->getWidth() - 2 * BASEUI_BODY_LR_MARGIN -
                                 ((graphics::currentResolution == graphics::ScreenResolution::High) ? 40 : 20) -
                                 ((nodeInfoLiteIsFavorite(node)) ? 10 : 0);
                if (availWidth < 0)
                    availWidth = 0;
                char truncatedEntry[96];
                graphics::UIRenderer::truncateStringWithEmotes(display, entryText.c_str(), truncatedEntry, sizeof(truncatedEntry),
                                                               availWidth);
                entryText = truncatedEntry;

                // Prepend "* " if this is a favorite
                if (nodeInfoLiteIsFavorite(node)) {
                    entryText = "* " + entryText;
                }
                graphics::UIRenderer::truncateStringWithEmotes(display, entryText.c_str(), truncatedEntry, sizeof(truncatedEntry),
                                                               availWidth);
                entryText = truncatedEntry;
            }
        }

        if (entryText.empty() || entryText == "Unknown")
            entryText = "?";

        // Highlight background (if selected)
        if (itemIndex == destIndex) {
            int scrollPadding = 8; // Reserve space for scrollbar
            display->fillRect(BASEUI_BODY_LR_MARGIN, yOffset + 2, display->getWidth() - scrollPadding - 2 * BASEUI_BODY_LR_MARGIN,
                              FONT_HEIGHT_SMALL - 5);
            display->setColor(BLACK);
        }

        // Draw entry text
        graphics::UIRenderer::drawStringWithEmotes(display, xOffset + 2 + BASEUI_BODY_LR_MARGIN, yOffset, entryText.c_str(),
                                                   FONT_HEIGHT_SMALL, 1, false);
        display->setColor(WHITE);

        // Draw key icon (after highlight)
        /*
        if (itemIndex >= numActiveChannels) {
            int nodeIndex = itemIndex - numActiveChannels;
            if (nodeIndex >= 0 && nodeIndex < static_cast<int>(this->filteredNodes.size())) {
                const meshtastic_NodeInfoLite *node = this->filteredNodes[nodeIndex].node;
                if (node && hasKeyForNode(node)) {
                    int iconX = display->getWidth() - key_symbol_width - 15;
                    int iconY = yOffset + (FONT_HEIGHT_SMALL - key_symbol_height) / 2;

                    if (itemIndex == destIndex) {
                        display->setColor(INVERSE);
                    } else {
                        display->setColor(WHITE);
                    }
                    display->drawXbm(iconX, iconY, key_symbol_width, key_symbol_height, key_symbol);
                }
            }
        }
        */
    }

    // Scrollbar
    if (totalEntries > visibleRows) {
        int scrollbarHeight = visibleRows * (FONT_HEIGHT_SMALL - 4);
        int totalScrollable = totalEntries;
        int scrollTrackX = display->getWidth() - 6 - BASEUI_BODY_LR_MARGIN;
        display->drawRect(scrollTrackX, rowYOffset, 4, scrollbarHeight);
        int scrollHeight = (scrollbarHeight * visibleRows) / totalScrollable;
        int scrollPos = rowYOffset + (scrollbarHeight * scrollIndex) / totalScrollable;
        display->fillRect(scrollTrackX, scrollPos, 4, scrollHeight);
    }
}

void CannedMessageModule::drawEmotePickerScreen(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    const int headerFontHeight = FONT_HEIGHT_SMALL; // Make sure this matches your actual small font height
    const int headerMargin = 2;                     // Extra pixels below header
    const int labelGap = 4;
    const int bitmapGapX = 4;

    const int maxEmoteHeight = graphics::EmoteRenderer::maxEmoteHeight();
    const int rowHeight = maxEmoteHeight + 2;

    // Place header at top (pushed down by the header margin), then compute start of emote list
    int headerY = y + BASEUI_HEADER_MARGIN;
    int listTop = headerY + headerFontHeight + headerMargin;

    int _visibleRows = (display->getHeight() - listTop - 2) / rowHeight;
    int numEmotes = graphics::numEmotes;

    // keep member variable in sync
    this->visibleRows = _visibleRows;

    // Clamp highlight index
    if (emotePickerIndex < 0)
        emotePickerIndex = 0;
    if (emotePickerIndex >= numEmotes)
        emotePickerIndex = numEmotes - 1;

    // Determine which emote is at the top
    int topIndex = emotePickerIndex - _visibleRows / 2;
    if (topIndex < 0)
        topIndex = 0;
    if (topIndex > numEmotes - _visibleRows)
        topIndex = std::max(0, numEmotes - _visibleRows);

    // Draw header/title
    display->setFont(FONT_SMALL);
    display->setTextAlignment(TEXT_ALIGN_CENTER);
    display->drawString(display->getWidth() / 2, headerY, "Select Emote");

    // Draw emote rows
    display->setTextAlignment(TEXT_ALIGN_LEFT);

    for (int vis = 0; vis < _visibleRows; ++vis) {
        int emoteIdx = topIndex + vis;
        if (emoteIdx >= numEmotes)
            break;
        const graphics::Emote &emote = graphics::emotes[emoteIdx];
        int rowY = listTop + vis * rowHeight;

        // Draw highlight box 2px taller than emote (1px margin above and below)
        if (emoteIdx == emotePickerIndex) {
            display->fillRect(x + BASEUI_BODY_LR_MARGIN, rowY, display->getWidth() - 8 - 2 * BASEUI_BODY_LR_MARGIN,
                              emote.height + 2);
            display->setColor(BLACK);
        }

        // Emote bitmap (left), centered inside the row
        int labelStartX = x + BASEUI_BODY_LR_MARGIN + bitmapGapX;
        const int emoteY = rowY + ((rowHeight - emote.height) / 2);
        display->drawXbm(labelStartX, emoteY, emote.width, emote.height, emote.bitmap);
        labelStartX += emote.width;

        // Emote label (right of bitmap)
        display->setFont(FONT_MEDIUM);
        int labelY = rowY + ((rowHeight - FONT_HEIGHT_MEDIUM) / 2);
        display->drawString(labelStartX + labelGap, labelY, emote.label);

        if (emoteIdx == emotePickerIndex)
            display->setColor(WHITE);
    }

    // Draw scrollbar if needed
    if (numEmotes > _visibleRows) {
        int scrollbarHeight = _visibleRows * rowHeight;
        int scrollTrackX = display->getWidth() - 6 - BASEUI_BODY_LR_MARGIN;
        display->drawRect(scrollTrackX, listTop, 4, scrollbarHeight);
        int scrollBarLen = std::max(6, (scrollbarHeight * _visibleRows) / numEmotes);
        int scrollBarPos = listTop + (scrollbarHeight * topIndex) / numEmotes;
        display->fillRect(scrollTrackX, scrollBarPos, 4, scrollBarLen);
    }
}

void CannedMessageModule::drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    this->displayHeight = display->getHeight(); // Store display height for later use
    char buffer[50];
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);

    // Never draw if state is outside our UI modes
    if (!(runState == CANNED_MESSAGE_RUN_STATE_ACTIVE || runState == CANNED_MESSAGE_RUN_STATE_FREETEXT ||
          runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION || runState == CANNED_MESSAGE_RUN_STATE_EMOTE_PICKER)) {
        return; // bail if not in a UI state that should render
    }

    // Emote Picker Screen
    if (this->runState == CANNED_MESSAGE_RUN_STATE_EMOTE_PICKER) {
        drawEmotePickerScreen(display, state, x, y); // <-- Call your emote picker drawer here
        return;
    }

    // Destination Selection
    if (this->runState == CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION) {
        drawDestinationSelectionScreen(display, state, x, y);
        return;
    }

    // Disabled Screen
    if (this->runState == CANNED_MESSAGE_RUN_STATE_DISABLED) {
        display->setTextAlignment(TEXT_ALIGN_LEFT);
        display->setFont(FONT_SMALL);
        display->drawString(10 + x + BASEUI_BODY_LR_MARGIN, y + FONT_HEIGHT_SMALL + BASEUI_HEADER_MARGIN,
                            "Canned Message\nModule disabled.");
        return;
    }

    // Free Text Input Screen
    if (this->runState == CANNED_MESSAGE_RUN_STATE_FREETEXT) {
        requestFocus();
#if defined(USE_EINK) && defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS) && !defined(MESHTASTIC_INCLUDE_INKHUD)
        static_cast<NicheGraphics::BaseUIEInkDisplay *>(display)->enableUnlimitedFastMode();
#elif defined(USE_EINK) && defined(USE_EINK_DYNAMICDISPLAY)
        EInkDynamicDisplay *einkDisplay = static_cast<EInkDynamicDisplay *>(display);
        einkDisplay->enableUnlimitedFastMode();
#endif
#if defined(USE_VIRTUAL_KEYBOARD)
        drawKeyboard(display, state, 0, 0);
#else
        display->setTextAlignment(TEXT_ALIGN_LEFT);
        display->setFont(FONT_SMALL);

        // Draw node/channel header at the top
        drawHeader(display, x, y, buffer);

        // Char count right-aligned
        if (runState != CANNED_MESSAGE_RUN_STATE_DESTINATION_SELECTION) {
            // The limit the editor keeps to, not the whole payload: the counter showed 33 left when no more could be typed
            const unsigned int used = this->freetext.length();
            int charsLeft = used < maxFreetextBytes() ? (int)(maxFreetextBytes() - used) : 0;
            snprintf(buffer, sizeof(buffer), "%d left", charsLeft);
            display->drawString(x + display->getWidth() - display->getStringWidth(buffer) - BASEUI_HEADER_LR_MARGIN,
                                y + BASEUI_HEADER_MARGIN, buffer);
        }

#if INPUTBROKER_SERIAL_TYPE == 1
        // Chatter Modifier key mode label (right side)
        {
            uint8_t mode = globalSerialKeyboard ? globalSerialKeyboard->getShift() : 0;
            const char *label = (mode == 0) ? "a" : (mode == 1) ? "A" : "#";

            display->setFont(FONT_SMALL);
            display->setTextAlignment(TEXT_ALIGN_LEFT);

            const int16_t th = FONT_HEIGHT_SMALL;
            const int16_t tw = display->getStringWidth(label);
            const int16_t padX = 3;
            const int16_t padY = 2;
            const int16_t r = 3;

            const int16_t bw = tw + padX * 2;
            const int16_t bh = th + padY * 2;

            const int16_t bx = x + display->getWidth() - bw - 2;
            const int16_t by = y + display->getHeight() - bh - 2;

            display->setColor(WHITE);
            display->fillRect(bx + r, by, bw - r * 2, bh);
            display->fillRect(bx, by + r, r, bh - r * 2);
            display->fillRect(bx + bw - r, by + r, r, bh - r * 2);
            display->fillCircle(bx + r, by + r, r);
            display->fillCircle(bx + bw - r - 1, by + r, r);
            display->fillCircle(bx + r, by + bh - r - 1, r);
            display->fillCircle(bx + bw - r - 1, by + bh - r - 1, r);

            display->setColor(BLACK);
            display->drawString(bx + padX, by + padY, label);
        }

        // LEFT-SIDE DESTINATION-HINT BOX (“Dest: Shift + ◄”)
        {
            display->setFont(FONT_SMALL);
            display->setTextAlignment(TEXT_ALIGN_LEFT);

            const char *label = "Dest: Shift + ";
            int16_t labelW = display->getStringWidth(label);

            // triangle size visually matches glyph height, not full line height
            const int triH = FONT_HEIGHT_SMALL - 3;
            const int triW = triH * 0.7;

            const int16_t padX = 3;
            const int16_t padY = 2;
            const int16_t r = 3;

            const int16_t bw = labelW + triW + padX * 2 + 2;
            const int16_t bh = FONT_HEIGHT_SMALL + padY * 2;

            const int16_t bx = x + 2;
            const int16_t by = y + display->getHeight() - bh - 2;

            // Rounded white box
            display->setColor(WHITE);
            display->fillRect(bx + r, by, bw - (r * 2), bh);
            display->fillRect(bx, by + r, r, bh - (r * 2));
            display->fillRect(bx + bw - r, by + r, r, bh - (r * 2));
            display->fillCircle(bx + r, by + r, r);
            display->fillCircle(bx + bw - r - 1, by + r, r);
            display->fillCircle(bx + r, by + bh - r - 1, r);
            display->fillCircle(bx + bw - r - 1, by + bh - r - 1, r);

            // Draw text
            display->setColor(BLACK);
            display->drawString(bx + padX, by + padY, label);

            // Perfectly center triangle on text baseline
            int16_t tx = bx + padX + labelW;
            int16_t ty = by + padY + (FONT_HEIGHT_SMALL / 2) - (triH / 2) - 1; // -1 for optical centering

            // ◄ Left-pointing triangle
            display->fillTriangle(tx + triW, ty,       // top-right
                                  tx, ty + triH / 2,   // left center
                                  tx + triW, ty + triH // bottom-right
            );
        }
#endif
        // Draw Free Text input with multi-emote support and proper line wrapping
        display->setColor(WHITE);
        {
            int inputY = y + FONT_HEIGHT_SMALL + BASEUI_HEADER_MARGIN;
            int inputX = x + BASEUI_BODY_LR_MARGIN;
            String msgWithCursor = this->drawWithCursor(this->freetext, this->cursor);
            drawWrappedEmoteText(display, inputX, inputY, msgWithCursor.c_str(),
                                 display->getWidth() - inputX - BASEUI_BODY_LR_MARGIN, FONT_HEIGHT_SMALL);
        }
        drawStrokeInput(display, x, y);
        drawHangulInput(display, x, y);
        drawCyrillicInput(display, x, y);
#endif
        return;
    }

    // Canned Messages List
    if (this->messagesCount > 0) {
        display->setTextAlignment(TEXT_ALIGN_LEFT);
        display->setFont(FONT_SMALL);

        // Precompute per-row heights based on emotes (centered if present)
        const int baseRowSpacing = FONT_HEIGHT_SMALL - 4;

        int topMsg;
        int _visibleRows;

        // Draw header (To: ...)
        drawHeader(display, x, y, buffer);

        // Shift message list upward by 3 pixels to reduce spacing between header and first message
        // Push the list below the header margin so the body starts clear of the reserved top area
        const int listYOffset = y + FONT_HEIGHT_SMALL - 3 + BASEUI_HEADER_MARGIN;
        _visibleRows = (display->getHeight() - listYOffset) / baseRowSpacing;

        // Figure out which messages are visible and their needed heights
        topMsg = (messagesCount > _visibleRows && currentMessageIndex >= _visibleRows - 1)
                     ? currentMessageIndex - _visibleRows + 2
                     : 0;
        int countRows = std::min(messagesCount, _visibleRows);

        // Draw all message rows with multi-emote support
        int yCursor = listYOffset;
        for (int vis = 0; vis < countRows; vis++) {
            int msgIdx = topMsg + vis;
            int lineY = yCursor;
            const char *msg = getMessageByIndex(msgIdx);
            int rowHeight = getRowHeightForEmoteText(msg, baseRowSpacing);
            bool _highlight = (msgIdx == currentMessageIndex);

            // Vertically center based on rowHeight
            int textYOffset = (rowHeight - FONT_HEIGHT_SMALL) / 2;

#ifdef USE_EINK
            int nextX = x + BASEUI_BODY_LR_MARGIN + (_highlight ? 12 : 0);
            if (_highlight)
                display->drawString(x + BASEUI_BODY_LR_MARGIN, lineY + textYOffset, ">");
#else
            int scrollPadding = 8;
            if (_highlight) {
                display->fillRect(x + BASEUI_BODY_LR_MARGIN, lineY,
                                  display->getWidth() - scrollPadding - 2 * BASEUI_BODY_LR_MARGIN, rowHeight);
                display->setColor(BLACK);
            }
            int nextX = x + BASEUI_BODY_LR_MARGIN + (_highlight ? 2 : 0);
#endif

            if (msg && *msg)
                drawCenteredEmoteText(display, nextX, lineY, rowHeight, msg);
#ifndef USE_EINK
            if (_highlight)
                display->setColor(WHITE);
#endif

            yCursor += rowHeight;
        }

        // Scrollbar
        if (messagesCount > _visibleRows) {
            int scrollHeight = display->getHeight() - listYOffset;
            int scrollTrackX = display->getWidth() - 6 - BASEUI_BODY_LR_MARGIN;
            display->drawRect(scrollTrackX, listYOffset, 4, scrollHeight);
            int barHeight = (scrollHeight * _visibleRows) / messagesCount;
            int scrollPos = listYOffset + (scrollHeight * topMsg) / messagesCount;
            display->fillRect(scrollTrackX, scrollPos, 4, barHeight);
        }
    }
}

// Return SNR limit based on modem preset
static float getSnrLimit(meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    switch (preset) {
    case PRESET(LONG_SLOW):
    case PRESET(LONG_MODERATE):
    case PRESET(LONG_FAST):
        return -6.0f;
    case PRESET(MEDIUM_SLOW):
    case PRESET(MEDIUM_FAST):
    case PRESET(MEDIUM_TURBO):
        return -5.5f;
    case PRESET(SHORT_SLOW):
    case PRESET(SHORT_FAST):
    case PRESET(SHORT_TURBO):
        return -4.5f;
    default:
        return -6.0f;
    }
}

// Return Good/Fair/Bad label and set 1-5 bars based on SNR and RSSI
static const char *getSignalGrade(float snr, int32_t rssi, float snrLimit, int &bars)
{
    // 5-bar logic: strength inside Good/Fair/Bad category
    if (snr > snrLimit && rssi > -10) {
        bars = 5; // very strong good
        return "Good";
    } else if (snr > snrLimit && rssi > -20) {
        bars = 4; // normal good
        return "Good";
    } else if (snr > 0 && rssi > -50) {
        bars = 3; // weaker good (on edge of fair)
        return "Good";
    } else if (snr > -10 && rssi > -100) {
        bars = 2; // fair
        return "Fair";
    } else {
        bars = 1; // bad
        return "Bad";
    }
}

ProcessMessage CannedMessageModule::handleReceived(const meshtastic_MeshPacket &mp)
{
    // Only process routing ACK/NACK packets that are responses to our own outbound
    if (mp.decoded.portnum == meshtastic_PortNum_ROUTING_APP && waitingForAck && mp.to == nodeDB->getNodeNum() &&
        mp.decoded.request_id == this->lastRequestId) // only ACKs for our last sent packet
    {
        if (mp.decoded.request_id != 0) {
            // Decode the routing response
            meshtastic_Routing decoded = meshtastic_Routing_init_default;
            pb_decode_from_bytes(mp.decoded.payload.bytes, mp.decoded.payload.size, meshtastic_Routing_fields, &decoded);

            // Determine ACK/NACK status
            bool isAck = (decoded.error_reason == meshtastic_Routing_Error_NONE);
            bool isFromDest = (mp.from == this->lastSentNode);
            bool wasBroadcast = (this->lastSentNode == NODENUM_BROADCAST);

            // Identify the responding node
            if (wasBroadcast && mp.from != nodeDB->getNodeNum()) {
                this->incoming = mp.from; // relayed by another node
            } else {
                this->incoming = this->lastSentNode; // direct reply
            }

            // Final ACK/NACK logic
            if (wasBroadcast) {
                // Any ACK counts for broadcast
                this->ack = isAck;
                waitingForAck = false;
            } else if (isFromDest) {
                // Only ACK from destination counts as final
                this->ack = isAck;
                waitingForAck = false;
            } else if (isAck) {
                // A relay ACK is not a delivery, so stay in waitingForAck. Clearing it here makes the
                // guard at the top reject the destination's own ACK and this stays RELAYED for good.
                this->ack = false;
            } else {
                // Explicit failure
                this->ack = false;
                waitingForAck = false;
            }

            // Update last sent StoredMessage with ACK/NACK/RELAYED result
            if (!messageStore.getMessages().empty()) {
                StoredMessage &last = const_cast<StoredMessage &>(messageStore.getMessages().back());
                if (last.sender == nodeDB->getNodeNum()) { // only update our own messages
                    if (wasBroadcast && isAck) {
                        last.ackStatus = AckStatus::ACKED;
                    } else if (isFromDest && isAck) {
                        last.ackStatus = AckStatus::ACKED;
                    } else if (!isFromDest && isAck) {
                        last.ackStatus = AckStatus::RELAYED;
                    } else {
                        last.ackStatus = AckStatus::NACKED;
                    }
                }
            }

            // Capture radio metrics
            this->lastRxRssi = mp.rx_rssi;
            this->lastRxSnr = mp.rx_snr;

            // Show overlay banner
            if (screen) {
                auto *display = screen->getDisplayDevice();
                graphics::BannerOverlayOptions opts;
                static char buf[128];

                const char *channelName = channels.getName(this->channel);
                const char *src = getNodeName(this->incoming);
                char nodeName[48];
                strncpy(nodeName, src, sizeof(nodeName) - 1);
                nodeName[sizeof(nodeName) - 1] = '\0';

                int availWidth =
                    display->getWidth() - ((graphics::currentResolution == graphics::ScreenResolution::High) ? 60 : 30);
                if (availWidth < 0)
                    availWidth = 0;

                size_t origLen = strlen(nodeName);
                while (nodeName[0] && display->getStringWidth(nodeName) > availWidth) {
                    nodeName[strlen(nodeName) - 1] = '\0';
                }
                if (strlen(nodeName) < origLen) {
                    strcat(nodeName, "...");
                }

                // Calculate signal quality and bars based on preset, SNR, and RSSI
                float snrLimit = getSnrLimit(config.lora.modem_preset);
                int bars = 0;
                const char *qualityLabel = getSignalGrade(this->lastRxSnr, this->lastRxRssi, snrLimit, bars);

                if (this->ack) {
                    if (this->lastSentNode == NODENUM_BROADCAST) {
                        snprintf(buf, sizeof(buf), "Message sent to\n#%s\n\nSignal: %s",
                                 (channelName && channelName[0]) ? channelName : "unknown", qualityLabel);
                    } else {
                        snprintf(buf, sizeof(buf), "DM sent to\n@%s\n\nSignal: %s", nodeName[0] ? nodeName : "unknown",
                                 qualityLabel);
                    }
                } else if (isAck && !isFromDest) {
                    // Relay ACK banner
                    snprintf(buf, sizeof(buf), "DM Relayed\n(Status Unknown)\n%s\n\nSignal: %s",
                             nodeName[0] ? nodeName : "unknown", qualityLabel);
                } else {
                    if (this->lastSentNode == NODENUM_BROADCAST) {
                        snprintf(buf, sizeof(buf), "Message failed to\n#%s",
                                 (channelName && channelName[0]) ? channelName : "unknown");
                    } else {
                        snprintf(buf, sizeof(buf), "DM failed to\n@%s", nodeName[0] ? nodeName : "unknown");
                    }
                }

                opts.message = buf;
                opts.durationMs = 3000;
                graphics::bannerSignalBars = bars; // tell banner renderer how many bars to draw
                screen->showOverlayBanner(opts);   // this triggers drawNotificationBox()
            }
        }
    }

    return ProcessMessage::CONTINUE;
}

void CannedMessageModule::loadProtoForModule()
{
    if (nodeDB->loadProto(cannedMessagesConfigFile, meshtastic_CannedMessageModuleConfig_size,
                          sizeof(meshtastic_CannedMessageModuleConfig), &meshtastic_CannedMessageModuleConfig_msg,
                          &cannedMessageModuleConfig) != LoadFileResult::LOAD_SUCCESS) {
        installDefaultCannedMessageModuleConfig();
    }
}
/**
 * @brief Save the module config to file.
 *
 * @return true On success.
 * @return false On error.
 */
bool CannedMessageModule::saveProtoForModule()
{
    bool okay = true;

#ifdef FSCom
    spiLock->lock();
    FSCom.mkdir("/prefs");
    spiLock->unlock();
#endif

    okay &= nodeDB->saveProto(cannedMessagesConfigFile, meshtastic_CannedMessageModuleConfig_size,
                              &meshtastic_CannedMessageModuleConfig_msg, &cannedMessageModuleConfig);

    return okay;
}

/**
 * @brief Fill configuration with default values.
 */
void CannedMessageModule::installDefaultCannedMessageModuleConfig()
{
#ifdef USERPREFS_CANNED_MESSAGES
    strncpy(cannedMessageModuleConfig.messages, USERPREFS_CANNED_MESSAGES, sizeof(cannedMessageModuleConfig.messages));
    cannedMessageModuleConfig.messages[sizeof(cannedMessageModuleConfig.messages) - 1] = '\0';
#else
    strncpy(cannedMessageModuleConfig.messages, "Hi|Bye|Yes|No|Ok", sizeof(cannedMessageModuleConfig.messages));
#endif
}

/**
 * @brief An admin message arrived to AdminModule. We are asked whether we want to handle that.
 *
 * @param mp The mesh packet arrived.
 * @param request The AdminMessage request extracted from the packet.
 * @param response The prepared response
 * @return AdminMessageHandleResult HANDLED if message was handled
 *   HANDLED_WITH_RESULT if a result is also prepared.
 */
AdminMessageHandleResult CannedMessageModule::handleAdminMessageForModule(const meshtastic_MeshPacket &mp,
                                                                          meshtastic_AdminMessage *request,
                                                                          meshtastic_AdminMessage *response)
{
    AdminMessageHandleResult result;

    switch (request->which_payload_variant) {
    case meshtastic_AdminMessage_get_canned_message_module_messages_request_tag:
        LOG_DEBUG("Client getting radio canned messages");
        this->handleGetCannedMessageModuleMessages(mp, response);
        result = AdminMessageHandleResult::HANDLED_WITH_RESPONSE;
        break;

    case meshtastic_AdminMessage_set_canned_message_module_messages_tag:
        LOG_DEBUG("Client getting radio canned messages");
        this->handleSetCannedMessageModuleMessages(request->set_canned_message_module_messages);
        result = AdminMessageHandleResult::HANDLED;
        break;

    default:
        result = AdminMessageHandleResult::NOT_HANDLED;
    }

    return result;
}

void CannedMessageModule::handleGetCannedMessageModuleMessages(const meshtastic_MeshPacket &req,
                                                               meshtastic_AdminMessage *response)
{
    if (req.decoded.want_response) {
        response->which_payload_variant = meshtastic_AdminMessage_get_canned_message_module_messages_response_tag;
        strncpy(response->get_canned_message_module_messages_response, cannedMessageModuleConfig.messages,
                sizeof(response->get_canned_message_module_messages_response));
    } // Don't send anything if not instructed to. Better than asserting.
}

void CannedMessageModule::handleSetCannedMessageModuleMessages(const char *from_msg)
{
    int changed = 0;

    if (*from_msg) {
        changed |= strcmp(cannedMessageModuleConfig.messages, from_msg);
        strncpy(cannedMessageModuleConfig.messages, from_msg, sizeof(cannedMessageModuleConfig.messages));
        LOG_TRACE("*** from_msg.text:%s", from_msg);
    }

    if (changed) {
        this->saveProtoForModule();
        if (splitConfiguredMessages()) {
            moduleConfig.canned_message.enabled = true;
        }
    }
}

unsigned int CannedMessageModule::maxFreetextBytes() const
{
#if !MESHTASTIC_EXCLUDE_ATAK
    // GeoChat leaves less room than a plain text payload. If the lookup fails (0), keep the plain
    // limit rather than wipe the draft; the send cuts the text to fit.
    if (AtakPluginModule::sendsTextAsGeoChat()) {
        const bool pki = sendsAsPki(dest);
        if (const size_t limit = AtakPluginModule::maxGeoChatBytes(dest, pki ? 0 : channel, pki))
            return limit;
    }
#endif
    // Below the payload size (meshtastic_Constants_DATA_PAYLOAD_LEN, 233)
    return 200 - (moduleConfig.canned_message.send_bell ? 1 : 0);
}

String CannedMessageModule::drawWithCursor(String text, int cursor)
{
    String result = text.substring(0, cursor) + "_" + text.substring(cursor);
    return result;
}

#if HAS_TOUCHSCREEN && !defined(USE_VIRTUAL_KEYBOARD)
unsigned int CannedMessageModule::freetextIndexAt(OLEDDisplay *display, int16_t tapX, int16_t tapY)
{
    if (!display)
        return cursor;

    // Same string, origin, width and font as drawFrame()'s freetext; its '_' marks the cursor
    const String drawn = drawWithCursor(freetext, cursor);
    const int inputX = BASEUI_BODY_LR_MARGIN;
    const int inputY = FONT_HEIGHT_SMALL + BASEUI_HEADER_MARGIN;
    constexpr int emoteSpacing = 2;
    display->setFont(FONT_SMALL);

    // The row under the tap; above the first row that row, below the last row the last
    size_t rowOffset = 0;
    std::string rowText;
    bool rowFound = false;
    layoutWrappedEmoteText(display, inputY, drawn.c_str(), display->getWidth() - inputX - BASEUI_BODY_LR_MARGIN,
                           FONT_HEIGHT_SMALL, emoteSpacing, [&](size_t offset, const char *line, int rowY, int rowHeight) {
                               if (rowFound)
                                   return;
                               rowOffset = offset;
                               rowText = line;
                               rowFound = tapY < rowY + rowHeight;
                           });

    // The boundary between characters (or whole emotes) nearest the tap
    size_t best = 0;
    int bestDistance = INT_MAX;
    for (size_t i = 0;;) {
        const int width = graphics::EmoteRenderer::measureStringWithEmotes(display, rowText.substr(0, i), graphics::emotes,
                                                                           graphics::numEmotes, emoteSpacing);
        const int distance = abs(inputX + width - tapX);
        if (distance < bestDistance) {
            bestDistance = distance;
            best = i;
        }
        if (i >= rowText.size())
            break;
        i += std::max<size_t>(firstWrappedTokenLen(rowText.c_str() + i), 1);
    }

    // Back to a freetext index: positions past the '_' shift down by its one byte
    const unsigned int drawnIndex = rowOffset + best;
    const unsigned int index = drawnIndex <= cursor ? drawnIndex : drawnIndex - 1;
    // A '_' inside an emote splits it in the drawn row, so snap to a whole character or emote of the draft
    return index >= freetext.length() ? freetext.length() : prevTokenBoundary(freetext, index + 1);
}
#endif

#endif
