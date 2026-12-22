#if !MESHTASTIC_EXCLUDE_PKI
#include "KeyVerificationModule.h"
#include "CryptoEngine.h"
#include "HardwareRNG.h"
#include "MeshService.h"
#include "RadioPathService.h"
#include "UptimeClock.h"
#include "gps/RTC.h"
#include "graphics/draw/MenuHandler.h"
#include "main.h"
#include "mesh/Throttle.h"
#include "meshUtils.h"
#include "modules/AdminModule.h"
#include "modules/NodeInfoModule.h"
#include <RNG.h>
#include <SHA256.h>

#define KEY_VERIFICATION_TIMEOUT_SECS 60
// Hard cap on one session, independent of the refreshable idle timeout above.
#define KEY_VERIFICATION_MAX_SESSION_MS (3 * 60 * 1000UL)
// Minimum spacing between remote-initiated sessions.
#define KEY_VERIFICATION_REMOTE_COOLDOWN_MS (60 * 1000UL)

KeyVerificationModule *keyVerificationModule;

namespace
{
void copyNodeLongNameOrUnknown(char *dest, size_t destSize, const meshtastic_NodeInfoLite *node)
{
    if (!dest || destSize == 0)
        return;
    const char *name = (node && nodeInfoLiteHasUser(node) && node->long_name[0]) ? node->long_name : "Unknown";
    strncpy(dest, name, destSize - 1);
    dest[destSize - 1] = '\0';
}

// Licensed (ham) operation has no PKI: a licensed node neither sends nor decrypts PKI packets, and the
// handshake's third message must be PKI-encrypted, so a session could only time out.
bool licensedRefusesKeyVerification()
{
    if (!owner.is_licensed)
        return false;
    LOG_WARN("Key verification is unavailable in licensed (ham) mode");
    return true;
}

bool sendAccepted(ErrorCode res)
{
    return res == ERRNO_OK || res == ERRNO_SHOULD_RELEASE; // anything else was released unsent
}
} // namespace

KeyVerificationModule::KeyVerificationModule()
    : ProtobufModule("KeyVerification", meshtastic_PortNum_KEY_VERIFICATION_APP, &meshtastic_KeyVerification_msg)
{
    ourPortNum = meshtastic_PortNum_KEY_VERIFICATION_APP;
}

AdminMessageHandleResult KeyVerificationModule::handleAdminMessageForModule(const meshtastic_MeshPacket &mp,
                                                                            meshtastic_AdminMessage *request,
                                                                            meshtastic_AdminMessage *response)
{
    updateState();
    if (request->which_payload_variant == meshtastic_AdminMessage_key_verification_tag && mp.from == 0) {
        LOG_DEBUG("Handling Key Verification Admin Message type %u", request->key_verification.message_type);

        if (request->key_verification.message_type == meshtastic_KeyVerificationAdmin_MessageType_INITIATE_VERIFICATION &&
            currentState == KEY_VERIFICATION_IDLE) {
            sendInitialRequest(request->key_verification.remote_nodenum);

        } else if (request->key_verification.message_type ==
                       meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER &&
                   request->key_verification.has_security_number && currentState == KEY_VERIFICATION_SENDER_AWAITING_NUMBER &&
                   request->key_verification.nonce == currentNonce) {
            processSecurityNumber(request->key_verification.security_number, mp.id);

        } else if (request->key_verification.message_type == meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY &&
                   request->key_verification.nonce == currentNonce) {
            commitVerifiedRemoteNode();
            resetToIdle();
        } else if (request->key_verification.message_type == meshtastic_KeyVerificationAdmin_MessageType_DO_NOT_VERIFY) {
            resetToIdle();
        }
        return AdminMessageHandleResult::HANDLED;
    }
    return AdminMessageHandleResult::NOT_HANDLED;
}

bool KeyVerificationModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_KeyVerification *r)
{
    return handleReceivedProtobuf(mp, r, RxContext{});
}

bool KeyVerificationModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_KeyVerification *r,
                                                   const RxContext &rx)
{
    // No refresh here: this runs before the sender is checked, so any node could hold the session open.
    updateState(false);
    // Note: pki_encrypted is not required here. The first response (M2) may arrive channel-encrypted in
    // the bootstrap case; the follow-on hash1 packet (M3) is required to be PKI in its branch below.
    if (mp.from != currentRemoteNode) { // because the inital connection request is handled in allocReply()
        return false;
    }
    if (currentState == KEY_VERIFICATION_IDLE) {
        return false; // if we're idle, the only acceptable message is an init, which should be handled by allocReply()
    }

    if (currentState == KEY_VERIFICATION_SENDER_HAS_INITIATED && r->nonce == currentNonce &&
        (r->hash2.size == 32 || r->hash2.size == COMMITMENT_SIZE) && r->hash1.size == 32) {
        hasCommitment = r->hash2.size == COMMITMENT_SIZE;
        memcpy(hash2, r->hash2.bytes, r->hash2.size);
        // The response carries the responder's public key in hash1. If we don't already hold it, stash it
        // as a pending key so the Router can PKI-encrypt our follow-on packet (committed to NodeDB on accept).
        auto *responderNode = nodeDB->getMeshNode(currentRemoteNode);
        if (responderNode == nullptr || responderNode->public_key.size != 32)
            crypto->setPendingPublicKey(currentRemoteNode, r->hash1.bytes);
        IF_SCREEN(screen->showNumberPicker("Enter Security Number", 60000, 6, false, [](uint32_t number_picked) -> void {
            keyVerificationModule->processSecurityNumber(number_picked);
        });)

        meshtastic_ClientNotification *cn = clientNotificationPool.allocZeroed();
        if (cn) {
            cn->level = meshtastic_LogRecord_Level_WARNING;
            cn->type = meshtastic_ClientNotification_NotificationType_KEY_VERIFICATION_NUMBER_REQUEST;
            snprintf(cn->message, sizeof(cn->message), "Enter Security Number for Key Verification");
            cn->which_payload_variant = meshtastic_ClientNotification_key_verification_number_request_tag;
            cn->payload_variant.key_verification_number_request.nonce = currentNonce;
            copyNodeLongNameOrUnknown(cn->payload_variant.key_verification_number_request.remote_longname,
                                      sizeof(cn->payload_variant.key_verification_number_request.remote_longname),
                                      nodeDB->getMeshNode(currentRemoteNode));
            service->sendClientNotification(cn);
        }
        LOG_INFO("Received hash2");
        if (rxContextIsValid(rx))
            currentRemoteRx = rx;
        currentNonceTimestamp = getTime(); // the protocol advanced, so extend the deadline
        currentState = KEY_VERIFICATION_SENDER_AWAITING_NUMBER;
        return true;

    } else if (currentState == KEY_VERIFICATION_RECEIVER_AWAITING_HASH1 && mp.pki_encrypted && r->hash1.size == 32 &&
               r->nonce == currentNonce) {
        if (memcmp(hash1, r->hash1.bytes, 32) == 0) {
            if (rxContextIsValid(rx))
                currentRemoteRx = rx; // the reveal goes back on the path this packet came in on
            // Before the prompt: the initiator can't finish without it, so this side must not either.
            if (hasCommitment && !sendReveal()) {
                LOG_WARN("Could not send the confirmation, ending key verification");
                resetToIdle();
                return true;
            }
            LOG_INFO("Hash1 matches");
            promptFinal(false);
            currentNonceTimestamp = getTime(); // the protocol advanced, so extend the deadline
            currentState = KEY_VERIFICATION_RECEIVER_AWAITING_USER;
            return true;
        }
        // A mismatch ends the session; trying again starts a new one.
        LOG_WARN("Hash1 did not match, ending key verification");
        resetToIdle();
        return true;

    } else if (currentState == KEY_VERIFICATION_SENDER_AWAITING_REVEAL && mp.pki_encrypted && r->hash2.size == COMMITMENT_SIZE &&
               r->nonce == currentNonce) {
        uint8_t opened[COMMITMENT_SIZE];
        computeHash2(r->hash2.bytes, opened, sizeof(opened));
        if (memcmp(opened, hash2, COMMITMENT_SIZE) != 0) {
            LOG_WARN("Commitment did not match, ending key verification");
            resetToIdle();
            return true;
        }
        if (rxContextIsValid(rx))
            currentRemoteRx = rx;
        currentNonceTimestamp = getTime(); // the protocol advanced, so extend the deadline
        currentState = KEY_VERIFICATION_SENDER_AWAITING_USER;
        promptFinal(true);
        return true;
    }
    return false;
}

void KeyVerificationModule::computeHash1(uint32_t number, const uint8_t *peerKey, bool isSender)
{
    // Both sides hash the initiator's node number and key first.
    const NodeNum ourNodeNum = nodeDB->getNodeNum();
    const NodeNum nodes[2] = {isSender ? ourNodeNum : currentRemoteNode, isSender ? currentRemoteNode : ourNodeNum};
    SHA256 hash;
    hash.reset();
    hash.update(&number, sizeof(number));
    hash.update(&currentNonce, sizeof(currentNonce));
    hash.update(nodes, sizeof(nodes));
    if (isSender)
        hash.update(owner.public_key.bytes, owner.public_key.size);
    hash.update(peerKey, 32);
    if (!isSender)
        hash.update(owner.public_key.bytes, owner.public_key.size);
    hash.finalize(hash1, 32);
    memcpy(comparedKey, peerKey, 32);
    hasComparedKey = true;
}

void KeyVerificationModule::computeHash2(const uint8_t *saltBytes, uint8_t *out, size_t outSize)
{
    SHA256 hash;
    hash.reset();
    hash.update(&currentNonce, sizeof(currentNonce));
    if (saltBytes)
        hash.update(saltBytes, COMMITMENT_SIZE);
    hash.update(hash1, 32);
    hash.finalize(out, outSize);
}

meshtastic_MeshPacket *KeyVerificationModule::allocForPeer(const meshtastic_KeyVerification &kv, bool pkiEncrypted)
{
    meshtastic_MeshPacket *p = allocDataProtobuf(kv);
    if (!p)
        return nullptr;
    p->to = currentRemoteNode;
    p->channel = 0;
    p->pki_encrypted = pkiEncrypted;
    p->priority = meshtastic_MeshPacket_Priority_HIGH;
    // Follow-ons go back on the peer's arrival path; the initial request has none and stays unbound.
    if (rxContextIsValid(currentRemoteRx)) {
        if (!radioPathService.validateRxContext(currentRemoteRx) ||
            !radioPathService.bindPacket(p, currentRemoteRx.path,
                                         radioPathService.channelForPath(currentRemoteRx.path, p->channel))) {
            LOG_WARN("Drop key verification follow-on: no arrival path");
            packetPool.release(p);
            return nullptr;
        }
    }
    return p;
}

bool KeyVerificationModule::sendReveal()
{
    meshtastic_KeyVerification reveal = meshtastic_KeyVerification_init_zero;
    reveal.nonce = currentNonce;
    reveal.hash2.size = COMMITMENT_SIZE;
    memcpy(reveal.hash2.bytes, salt, COMMITMENT_SIZE);
    meshtastic_MeshPacket *p = allocForPeer(reveal, true);
    if (!p)
        return false;
    p->want_ack = true; // without it the initiator never reaches its final prompt
    return sendAccepted(service->sendToMesh(p, RX_SRC_LOCAL, true));
}

bool KeyVerificationModule::sendInitialRequest(NodeNum remoteNode)
{
    LOG_DEBUG("keyVerification start");
    if (licensedRefusesKeyVerification()) {
        meshtastic_ClientNotification *cn = clientNotificationPool.allocZeroed();
        if (cn) {
            cn->level = meshtastic_LogRecord_Level_WARNING;
            cn->type = meshtastic_ClientNotification_NotificationType_KEY_VERIFICATION_LICENSED_UNAVAILABLE;
            snprintf(cn->message, sizeof(cn->message), "Key verification is unavailable in licensed (ham) mode");
            service->sendClientNotification(cn);
        }
        return false;
    }
    // generate nonce
    updateState(false);
    if (currentState != KEY_VERIFICATION_IDLE) {
        IF_SCREEN(graphics::menuHandler::menuQueue = graphics::menuHandler::ThrottleMessage;)
        return false;
    }
    updateState(true);
    // The nonce binds the handshake, so draw it from the hardware RNG (falling back to the CSPRNG)
    // under cryptLock, as allocReply does for the security number. random() is both predictable and
    // only 32 bits wide, leaving half of this nonce zero.
    {
        concurrency::LockGuard g(cryptLock);
        if (!HardwareRNG::fill((uint8_t *)&currentNonce, sizeof(currentNonce)))
            CryptRNG.rand((uint8_t *)&currentNonce, sizeof(currentNonce));
    }
    currentNonceTimestamp = getTime();
    sessionStartedMs = Time::getMillis(); // the clock Throttle compares it against in updateState()
    currentRemoteNode = remoteNode;
    currentRemoteRx = RxContext{};
    meshtastic_KeyVerification KeyVerification = meshtastic_KeyVerification_init_zero;
    KeyVerification.nonce = currentNonce;
    KeyVerification.hash2.size = 0;
    // Carry our public key in the otherwise-unused hash1 field so a peer that does not yet hold our
    // key can learn it from this first message (bootstrap / onboarding).
    KeyVerification.hash1.size = 32;
    memcpy(KeyVerification.hash1.bytes, owner.public_key.bytes, 32);
    // Only request PKI when we already hold the destination's key. Otherwise this first message goes out
    // channel-encrypted (the Router falls back) so the peer can bootstrap from the key carried in hash1.
    auto *remoteNodePtr = nodeDB->getMeshNode(remoteNode);
    meshtastic_MeshPacket *p = allocForPeer(KeyVerification, remoteNodePtr != nullptr && remoteNodePtr->public_key.size == 32);
    if (!p)
        return false;
    p->decoded.want_response = true;
    if (!sendAccepted(service->sendToMesh(p, RX_SRC_LOCAL, true))) {
        resetToIdle(); // no reply can come, so leave the slot free for another try
        return false;
    }

    currentState = KEY_VERIFICATION_SENDER_HAS_INITIATED;
    return true;
}

meshtastic_MeshPacket *KeyVerificationModule::allocReply()
{
    if (licensedRefusesKeyVerification()) {
        ignoreRequest = true; // no NAK: the requester times out as it would against a busy node
        return nullptr;
    }
    updateState();
    if (currentState != KEY_VERIFICATION_IDLE) {
        LOG_WARN("Key Verification requested, but already in a request");
        ignoreRequest = true; // do not let the busy path emit a NAK back to the requester
        return nullptr;
    }
    // Opening a session raises a banner and locks the only slot, before the peer has authenticated.
    if (lastRemoteSessionMs != 0 && Throttle::isWithinTimespanMs(lastRemoteSessionMs, KEY_VERIFICATION_REMOTE_COOLDOWN_MS)) {
        LOG_WARN("Key Verification requested, but within cooldown");
        ignoreRequest = true;
        return nullptr;
    }
    sessionStartedMs = Time::getMillis(); // the clock Throttle compares it against in updateState()
    sessionFromRemote = true;
    currentState = KEY_VERIFICATION_RECEIVER_AWAITING_HASH1;
    currentRemoteRx = RxContext{};
    if (currentRequest) {
        const RxContext reqRx = radioPathService.rxContextFor(currentRequest);
        if (rxContextIsValid(reqRx))
            currentRemoteRx = reqRx;
    }

    auto req = *currentRequest;
    const auto &p = req.decoded;
    meshtastic_KeyVerification scratch;
    meshtastic_KeyVerification response = meshtastic_KeyVerification_init_zero;
    meshtastic_MeshPacket *responsePacket = nullptr;
    pb_decode_from_bytes(p.payload.bytes, p.payload.size, &meshtastic_KeyVerification_msg, &scratch);

    currentNonce = scratch.nonce;
    response.nonce = scratch.nonce;
    currentRemoteNode = req.from;
    currentNonceTimestamp = getTime();
    // The security number is the handshake's MitM-resistance entropy, so draw it from the hardware
    // RNG (falling back to the CSPRNG used for key material), never the predictable random().
    // Hold cryptLock like xeddsa_sign does: on nRF52 the fill toggles the CC310 that packet crypto
    // on the BLE task also uses, and the CryptRNG state is shared with the signing path.
    uint32_t securityEntropy = 0;
    {
        concurrency::LockGuard g(cryptLock);
        if (!HardwareRNG::fill((uint8_t *)&securityEntropy, sizeof(securityEntropy)))
            CryptRNG.rand((uint8_t *)&securityEntropy, sizeof(securityEntropy));
        if (!HardwareRNG::fill(salt, sizeof(salt)))
            CryptRNG.rand(salt, sizeof(salt));
    }
    currentSecurityNumber = (securityEntropy % 999999) + 1;

    // Resolve the requester's public key: from the PKI envelope, else carried in hash1 (bootstrap).
    // Stash unknown keys as pending (committed to NodeDB only once verification is accepted).
    const uint8_t *senderKey = nullptr;
    if (currentRequest->pki_encrypted && currentRequest->public_key.size == 32) {
        senderKey = currentRequest->public_key.bytes; // this is bizarre, fixme
    } else if (scratch.hash1.size == 32) {
        senderKey = scratch.hash1.bytes;
    }
    if (senderKey == nullptr) {
        LOG_WARN("Key Verification request without a usable public key");
        resetToIdle();
        return nullptr;
    }
    auto *senderNode = nodeDB->getMeshNode(currentRemoteNode);
    bool senderKeyInNodeDB = (senderNode != nullptr && senderNode->public_key.size == 32);
    if (!senderKeyInNodeDB)
        crypto->setPendingPublicKey(currentRemoteNode, senderKey);

    computeHash1(currentSecurityNumber, senderKey, false);
    // Carry our public key in hash1 of the response so the requester can bootstrap our key as well.
    response.hash1.size = 32;
    memcpy(response.hash1.bytes, owner.public_key.bytes, 32);
    // A reply to a held key carries hash2. A bootstrap reply always carries the salted form, confirmed in step 5
    // of the handshake described in the header.
    hasCommitment = !senderKeyInNodeDB;
    response.hash2.size = hasCommitment ? COMMITMENT_SIZE : 32;
    computeHash2(hasCommitment ? salt : nullptr, response.hash2.bytes, response.hash2.size);

    responsePacket = allocDataProtobuf(response);
    if (!responsePacket) {
        LOG_WARN("Key Verification response allocation failed");
        ignoreRequest = true;
        resetToIdle();
        return nullptr;
    }

    // PKI-encrypt the response only if we already held the requester's key. In the bootstrap case it goes
    // out channel-encrypted so the requester (who lacks our key) can decode it and read hash1.
    responsePacket->pki_encrypted = senderKeyInNodeDB;
    IF_SCREEN(snprintf(message, 25, "Security Number \n%03u %03u", currentSecurityNumber / 1000, currentSecurityNumber % 1000);
              screen->showSimpleBanner(message, 30000); LOG_DEBUG("%s", message);)
    meshtastic_ClientNotification *cn = clientNotificationPool.allocZeroed();
    if (cn) {
        cn->level = meshtastic_LogRecord_Level_WARNING;
        cn->type = meshtastic_ClientNotification_NotificationType_KEY_VERIFICATION_NUMBER_INFORM;
        snprintf(cn->message, sizeof(cn->message), "Incoming Key Verification.\nSecurity Number\n%03u %03u",
                 currentSecurityNumber / 1000, currentSecurityNumber % 1000);
        cn->which_payload_variant = meshtastic_ClientNotification_key_verification_number_inform_tag;
        cn->payload_variant.key_verification_number_inform.nonce = currentNonce;
        copyNodeLongNameOrUnknown(cn->payload_variant.key_verification_number_inform.remote_longname,
                                  sizeof(cn->payload_variant.key_verification_number_inform.remote_longname),
                                  nodeDB->getMeshNode(currentRemoteNode));
        cn->payload_variant.key_verification_number_inform.security_number = currentSecurityNumber;
        service->sendClientNotification(cn);
    }
    LOG_DEBUG("Security Number %04u, nonce %llu", currentSecurityNumber, currentNonce);
    return responsePacket;
}

void KeyVerificationModule::processSecurityNumber(uint32_t incomingNumber, uint32_t requestId)
{
    if (currentState != KEY_VERIFICATION_SENDER_AWAITING_NUMBER)
        return; // the on-screen picker can outlive the step that opened it
    uint8_t scratch_hash[32] = {0};
    LOG_DEBUG("received security number: %u", incomingNumber);
    meshtastic_NodeInfoLite *remoteNodePtr = nodeDB->getMeshNode(currentRemoteNode);
    // Resolve the remote public key: NodeDB if known, otherwise the pending key learned during this
    // handshake (bootstrap case).
    meshtastic_NodeInfoLite_public_key_t remotePublic = {0, {0}};
    if (remoteNodePtr != nullptr && remoteNodePtr->public_key.size == 32) {
        remotePublic = remoteNodePtr->public_key;
    } else if (!crypto->getPendingPublicKey(currentRemoteNode, remotePublic)) {
        LOG_WARN("No public key available for remote node, aborting key verification");
        resetToIdle();
        return;
    }
    computeHash1(incomingNumber, remotePublic.bytes, true);
    computeHash2(nullptr, scratch_hash, sizeof(scratch_hash));

    // A commitment is checked later, when the peer's salt arrives.
    if (!hasCommitment && memcmp(scratch_hash, hash2, 32) != 0) {
        LOG_WARN("Hash2 did not match");
        return; // should probably throw an error of some sort
    }
    currentSecurityNumber = incomingNumber;

    meshtastic_KeyVerification KeyVerification = meshtastic_KeyVerification_init_zero;
    KeyVerification.nonce = currentNonce;
    KeyVerification.hash2.size = 0;
    KeyVerification.hash1.size = 32;
    memcpy(KeyVerification.hash1.bytes, hash1, 32);
    meshtastic_MeshPacket *p = allocForPeer(KeyVerification, true);
    if (!p)
        return;
    p->decoded.want_response = true;
    if (hasCommitment) {
        p->want_ack = true;
        if (!sendAccepted(service->sendToMesh(p, RX_SRC_LOCAL, true)))
            return;                        // still on the number step, so the user can enter it again
        currentNonceTimestamp = getTime(); // the protocol advanced, so extend the deadline
        currentState = KEY_VERIFICATION_SENDER_AWAITING_REVEAL;
        // Clients take an ack with no notification before it as a wrong number, so tell them it is not known yet.
        meshtastic_ClientNotification *cn = clientNotificationPool.allocZeroed();
        if (cn) {
            cn->level = meshtastic_LogRecord_Level_INFO;
            cn->has_reply_id = requestId != 0;
            cn->reply_id = requestId;
            strncpy(cn->message, "Waiting for the other node to check the security number", sizeof(cn->message) - 1);
            service->sendClientNotification(cn);
        }
        return;
    }
    service->sendToMesh(p, RX_SRC_LOCAL, true);
    currentState = KEY_VERIFICATION_SENDER_AWAITING_USER;
    promptFinal(true);
}

void KeyVerificationModule::promptFinal(bool isSender)
{
    memset(message, 0, sizeof(message));
    snprintf(message, sizeof(message), "Verification: \n");
    generateVerificationCode(message + 15);
    static const char *optionsArray[] = {"Reject", "Accept"};
    // Don't try to put the array definition in the macro. Does not work with curly braces.
    // The initiator's menu builds its own copy of the message.
    IF_SCREEN(
        if (isSender) { screen->requestMenu(graphics::menuHandler::KeyVerificationFinalPrompt); } else {
            graphics::BannerOverlayOptions options;
            options.message = message;
            options.durationMs = 30000;
            options.optionsArrayPtr = optionsArray;
            options.optionsCount = 2;
            options.notificationType = graphics::notificationTypeEnum::selection_picker;
            options.bannerCallback = [](int selected) {
                LOG_DEBUG("User selected %d for key verification", selected);
                if (selected == 1) {
                    keyVerificationModule->commitVerifiedRemoteNode();
                }
            };
            screen->showOverlayBanner(options);
        })
    // A node driven from a client has only this notification to show the code.
    meshtastic_ClientNotification *cn = clientNotificationPool.allocZeroed();
    if (cn) {
        cn->level = meshtastic_LogRecord_Level_WARNING;
        cn->type = isSender ? meshtastic_ClientNotification_NotificationType_KEY_VERIFICATION_FINAL_OUTGOING
                            : meshtastic_ClientNotification_NotificationType_KEY_VERIFICATION_FINAL_INCOMING;
        snprintf(cn->message, sizeof(cn->message), "Final confirmation for %s manual key verification %s",
                 isSender ? "outgoing" : "incoming", message);
        cn->which_payload_variant = meshtastic_ClientNotification_key_verification_final_tag;
        cn->payload_variant.key_verification_final.nonce = currentNonce;
        copyNodeLongNameOrUnknown(cn->payload_variant.key_verification_final.remote_longname,
                                  sizeof(cn->payload_variant.key_verification_final.remote_longname),
                                  nodeDB->getMeshNode(currentRemoteNode));
        cn->payload_variant.key_verification_final.isSender = isSender;
        strncpy(cn->payload_variant.key_verification_final.verification_characters, message + 15,
                sizeof(cn->payload_variant.key_verification_final.verification_characters) - 1);
        service->sendClientNotification(cn);
    }
    LOG_INFO("%s", message);
}

void KeyVerificationModule::updateState(bool resetTimer)
{
    if (currentState != KEY_VERIFICATION_IDLE) {
        uint32_t now = getTime();
        // Absolute cap first: it is millis() based, so it bounds the session even when the RTC is unset.
        if (!Throttle::isWithinTimespanMs(sessionStartedMs, KEY_VERIFICATION_MAX_SESSION_MS)) {
            resetToIdle();
        } else if (now - currentNonceTimestamp >= KEY_VERIFICATION_TIMEOUT_SECS) {
            resetToIdle();
        } else if (resetTimer) {
            currentNonceTimestamp = now;
        }
    }
}

void KeyVerificationModule::resetToIdle()
{
    memset(hash1, 0, 32);
    memset(hash2, 0, 32);
    memset(comparedKey, 0, 32);
    hasComparedKey = false;
    memset(salt, 0, sizeof(salt));
    hasCommitment = false;
    memset(message, 0, sizeof(message)); // so a later session never shows this one's code
    if (sessionFromRemote)
        lastRemoteSessionMs = Time::skipZero(Time::getMillis()); // start the cooldown when the session ends, not when it opened
    sessionFromRemote = false;
    currentNonce = 0;
    currentNonceTimestamp = 0;
    sessionStartedMs = 0;
    currentSecurityNumber = 0;
    currentRemoteNode = 0;
    currentRemoteRx = RxContext{};
    currentState = KEY_VERIFICATION_IDLE;
    // Discard any not-yet-verified key learned during this handshake; on reject/timeout it is never trusted.
    crypto->clearPendingPublicKey();
}

void KeyVerificationModule::forgetNode(NodeNum n)
{
    if (n != 0 && n == currentRemoteNode)
        resetToIdle();
}

void KeyVerificationModule::commitVerifiedRemoteNode()
{
    // Only commit once the handshake has reached the user's final confirmation: the security
    // number checked out (initiator) or hash1 matched (responder).
    if (currentState != KEY_VERIFICATION_SENDER_AWAITING_USER && currentState != KEY_VERIFICATION_RECEIVER_AWAITING_USER) {
        LOG_WARN("Key verification not awaiting confirmation, not committing");
        return;
    }
    if (!hasComparedKey) {
        LOG_WARN("Key verification: no compared key");
        resetToIdle();
        return;
    }
    // A session that started without a key for the peer compared the one it carried, held as the pending
    // key. Only such a session may install a key; any other compared a row that has since gone or lost
    // its key, and confirming it must not put that key back.
    meshtastic_NodeInfoLite_public_key_t pending = {0, {0}};
    const bool bootstrap = crypto->getPendingPublicKey(currentRemoteNode, pending) && memcmp(pending.bytes, comparedKey, 32) == 0;
    // An initiator that did not know the responder can reach this with no NodeDB entry for it: this module
    // consumes the hash2 reply, so the routing module never sniffs it into NodeDB.
    meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(currentRemoteNode);
    if (!node && bootstrap)
        node = nodeDB->getOrCreateMeshNode(currentRemoteNode); // a warm-tier row returns with its key, checked below
    if (!node || (node->public_key.size != 32 && !bootstrap)) {
        LOG_WARN("Key verification: no key for 0x%08x", currentRemoteNode);
        resetToIdle();
        return;
    }
    // Mark only the key the numbers were computed over. A NodeInfo heard during the handshake can fill
    // an empty key slot with another key, and the user's confirmation says nothing about that one.
    if (node->public_key.size != 32) {
        node->public_key.size = 32;
        memcpy(node->public_key.bytes, comparedKey, 32);
    } else if (memcmp(node->public_key.bytes, comparedKey, 32) != 0) {
        LOG_WARN("Key verification: key of 0x%08x changed", currentRemoteNode);
        resetToIdle();
        return;
    }
    node->bitfield |= NODEINFO_BITFIELD_IS_KEY_MANUALLY_VERIFIED_MASK;
    // Re-commit via the bare-key primitive: writing the same bytes back is a no-op for the hot
    // store, but it routes the TrafficManagement write-through. ManuallyVerified: the user just
    // confirmed possession of exactly this key - the strongest provenance that cache can carry.
    if (node->public_key.size == 32)
        nodeDB->commitRemoteKey(currentRemoteNode, node->public_key.bytes, NodeDB::KeyCommitTrust::ManuallyVerified);
    LOG_INFO("Node 0x%08x manually verified with security number %u", currentRemoteNode, currentSecurityNumber);
    if (nodeInfoModule)
        nodeInfoModule->sendOurNodeInfo(currentRemoteNode, false, node->channel, true,
                                        rxContextIsValid(currentRemoteRx) ? &currentRemoteRx : nullptr);
    resetToIdle(); // the session is over; also clears the pending key
    // Persist the committed key and verified flag so manual verification survives a reboot.
    nodeDB->saveToDisk(SEGMENT_NODEDATABASE);
}

void KeyVerificationModule::generateVerificationCode(char *readableCode)
{
    for (int i = 0; i < 4; i++) {
        // drop the two highest significance bits, then encode as a base64
        readableCode[i] = (hash1[i] >> 2) + 48; // not a standardized base64, but workable and avoids having a dictionary.
    }
    readableCode[4] = ' ';
    for (int i = 5; i < 9; i++) {
        // drop the two highest significance bits, then encode as a base64
        readableCode[i] = (hash1[i] >> 2) + 48; // not a standardized base64, but workable and avoids having a dictionary.
    }
}
#endif
