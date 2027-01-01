// The KeyVerificationModule handshake, both roles in one process.
//
// Under test: sendInitialRequest(), allocReply(), handleReceivedProtobuf(), the admin
// PROVIDE_SECURITY_NUMBER/DO_VERIFY path and updateState() in src/modules/KeyVerificationModule.cpp.
// Why: the security number is the MitM check; a mismatch that still reaches AWAITING_USER would
// mark an unverified key as manually verified and persist it.
// Regression guarded: processSecurityNumber() accepting a hash mismatch, and a stale session that
// never returns to IDLE.
// Also: the final code reaching the clients. Comparing it is what catches a substituted key, and a node
// driven from an app has no screen to show it on, only the KeyVerificationFinal notification. The
// initiator's notification lost its code when the final prompt moved to the BaseUI menu, and
// verification_characters, the field the web client displays, was never filled on either side.
#include "MeshTypes.h" // before TestUtil.h
#include "TestUtil.h"
#include <cstring>
#include <pb_decode.h>
#include <unity.h>
#include <vector>

#if !(MESHTASTIC_EXCLUDE_PKI)

#include "UptimeClock.h"
#include "mesh/CryptoEngine.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioInterface.h"
#include "mesh/Router.h"
#include "modules/KeyVerificationModule.h"
#include "support/MockMeshService.h"
#include <SHA256.h>

namespace
{
constexpr NodeNum NODE_A = 0x11111111;
constexpr NodeNum NODE_B = 0x22222222;

class CaptureRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t, bool = false) override { return 0; }
};

// Capture the packet so the test carries it by hand. Like the real TX queue, keep it alive until
// tearDown: sendToMesh() still reads it after sendLocal() returns, to copy it to the phone.
class CaptureRouter : public Router
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        // As the real router does: a rejected packet is released here, SHOULD_RELEASE leaves it to the caller.
        if (sendResult != ERRNO_OK) {
            if (sendResult != ERRNO_SHOULD_RELEASE)
                packetPool.release(p);
            return sendResult;
        }
        packets.push_back(*p);
        held.push_back(p);
        return ERRNO_OK;
    }
    void releaseHeld()
    {
        for (auto *p : held)
            packetPool.release(p);
        held.clear();
    }
    std::vector<meshtastic_MeshPacket> packets;
    std::vector<meshtastic_MeshPacket *> held;
    ErrorCode sendResult = ERRNO_OK;
};

class CaptureService : public MockMeshService
{
  public:
    void sendClientNotification(meshtastic_ClientNotification *n) override
    {
        notes.push_back(*n);
        MockMeshService::sendClientNotification(n);
    }
    std::vector<meshtastic_ClientNotification> notes;
};

class TestKeyVerification : public KeyVerificationModule
{
  public:
    using KeyVerificationModule::allocReply;
    using KeyVerificationModule::handleAdminMessageForModule;
    using KeyVerificationModule::handleReceivedProtobuf;
    using MeshModule::currentRequest;
    bool failReveal = false;
    bool sendReveal() override { return !failReveal && KeyVerificationModule::sendReveal(); }
};

CaptureRouter *testRouter;
CaptureService *serviceMock;
NodeDB *testNodeDB;
TestKeyVerification *moduleA;
TestKeyVerification *moduleB;
meshtastic_User ownerA, ownerB;
meshtastic_KeyVerification lastReply; // NODE_B's answer in the latest exchangeToNumberPicker()

void switchTo(NodeNum node, const meshtastic_User &own)
{
    myNodeInfo.my_node_num = node;
    owner = own;
}

void installKey(NodeNum node, const meshtastic_User &u)
{
    meshtastic_NodeInfoLite *n = testNodeDB->getOrCreateMeshNode(node);
    TEST_ASSERT_NOT_NULL(n);
    n->public_key.size = u.public_key.size;
    memcpy(n->public_key.bytes, u.public_key.bytes, u.public_key.size);
}

void startHandshake()
{
    testRouter->packets.clear();
    switchTo(NODE_A, ownerA);
    TEST_ASSERT_TRUE(moduleA->sendInitialRequest(NODE_B));
    TEST_ASSERT_EQUAL(1, testRouter->packets.size());
}

meshtastic_KeyVerification decode(const meshtastic_MeshPacket &p)
{
    meshtastic_KeyVerification kv = meshtastic_KeyVerification_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_KeyVerification_msg, &kv));
    return kv;
}

// A's init -> B's reply -> A sees hash2. Returns A's nonce; B's security number is in its notification.
uint64_t exchangeToNumberPicker(uint32_t &securityNumber)
{
    startHandshake();
    meshtastic_MeshPacket m1 = testRouter->packets.back();

    switchTo(NODE_B, ownerB);
    moduleB->currentRequest = &m1;
    serviceMock->notes.clear();
    meshtastic_MeshPacket *reply = moduleB->allocReply();
    TEST_ASSERT_NOT_NULL(reply);
    meshtastic_MeshPacket m2 = *reply;
    packetPool.release(reply);
    m2.from = NODE_B;
    m2.to = NODE_A;

    bool haveNumber = false;
    for (const auto &n : serviceMock->notes) {
        if (n.which_payload_variant == meshtastic_ClientNotification_key_verification_number_inform_tag) {
            securityNumber = n.payload_variant.key_verification_number_inform.security_number;
            haveNumber = true;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(haveNumber, "the responder must tell its user the security number");

    switchTo(NODE_A, ownerA);
    serviceMock->notes.clear();
    meshtastic_KeyVerification kv2 = decode(m2);
    lastReply = kv2;
    TEST_ASSERT_TRUE(moduleA->handleReceivedProtobuf(m2, &kv2));

    uint64_t nonce = 0;
    for (const auto &n : serviceMock->notes) {
        if (n.which_payload_variant == meshtastic_ClientNotification_key_verification_number_request_tag) {
            nonce = n.payload_variant.key_verification_number_request.nonce;
        }
    }
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, nonce, "the initiator must ask its user for the number");
    return nonce;
}

bool admin(TestKeyVerification *module, meshtastic_KeyVerificationAdmin_MessageType type, uint64_t nonce, uint32_t number = 0,
           uint32_t packetId = 0)
{
    meshtastic_AdminMessage req = meshtastic_AdminMessage_init_zero;
    req.which_payload_variant = meshtastic_AdminMessage_key_verification_tag;
    req.key_verification.message_type = type;
    req.key_verification.nonce = nonce;
    if (type == meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER) {
        req.key_verification.has_security_number = true;
        req.key_verification.security_number = number;
    }
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = 0;
    mp.id = packetId;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    meshtastic_AdminMessage resp = meshtastic_AdminMessage_init_zero;
    return module->handleAdminMessageForModule(mp, &req, &resp) == AdminMessageHandleResult::HANDLED;
}

bool verified(NodeNum node)
{
    meshtastic_NodeInfoLite *n = testNodeDB->getMeshNode(node);
    return n && (n->bitfield & NODEINFO_BITFIELD_IS_KEY_MANUALLY_VERIFIED_MASK);
}
} // namespace

void setUp(void)
{
    owner = meshtastic_User_init_zero;
    owner.is_licensed = false;
    testNodeDB = new NodeDB();
    nodeDB = testNodeDB;
    testRouter = new CaptureRouter();
    testRouter->addInterface(std::unique_ptr<RadioInterface>(new CaptureRadio()));
    router = testRouter;
    serviceMock = new CaptureService();
    service = serviceMock;
    moduleA = new TestKeyVerification();
    moduleB = new TestKeyVerification();
    keyVerificationModule = moduleA;

    ownerA = meshtastic_User_init_zero;
    ownerB = meshtastic_User_init_zero;
    ownerA.is_licensed = ownerB.is_licensed = false;
    uint8_t pubA[32], privA[32], pubB[32], privB[32];
    crypto->generateKeyPair(pubA, privA);
    crypto->generateKeyPair(pubB, privB);
    ownerA.public_key.size = ownerB.public_key.size = 32;
    memcpy(ownerA.public_key.bytes, pubA, 32);
    memcpy(ownerB.public_key.bytes, pubB, 32);
    installKey(NODE_A, ownerA);
    installKey(NODE_B, ownerB);
    switchTo(NODE_A, ownerA);
}

void tearDown(void)
{
    Time::useRealClock();
    keyVerificationModule = nullptr;
    delete moduleA;
    delete moduleB;
    moduleA = moduleB = nullptr;
    while (auto *toPhone = serviceMock->getForPhone()) // sendToMesh's copies for the phone
        serviceMock->releaseToPool(toPhone);
    service = nullptr;
    delete serviceMock;
    serviceMock = nullptr;
    router = nullptr;
    testRouter->releaseHeld();
    delete testRouter;
    testRouter = nullptr;
    nodeDB = nullptr;
    delete testNodeDB;
    testNodeDB = nullptr;
    owner = meshtastic_User_init_zero;
}

void test_handshake_right_number_marks_both_sides_verified(void)
{
    uint32_t number = 0;
    const uint64_t nonce = exchangeToNumberPicker(number);

    switchTo(NODE_A, ownerA);
    testRouter->packets.clear();
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number);
    TEST_ASSERT_EQUAL(1, testRouter->packets.size());
    meshtastic_MeshPacket m3 = testRouter->packets.back();
    m3.from = NODE_A;
    m3.to = NODE_B;
    TEST_ASSERT_TRUE_MESSAGE(m3.pki_encrypted, "the responder only accepts the hash over PKI");

    switchTo(NODE_B, ownerB);
    meshtastic_KeyVerification kv3 = decode(m3);
    TEST_ASSERT_TRUE(moduleB->handleReceivedProtobuf(m3, &kv3));

    switchTo(NODE_A, ownerA);
    TEST_ASSERT_TRUE(admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce));
    TEST_ASSERT_TRUE(verified(NODE_B));

    switchTo(NODE_B, ownerB);
    TEST_ASSERT_TRUE(admin(moduleB, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce));
    TEST_ASSERT_TRUE(verified(NODE_A));
}

void test_handshake_final_code_reaches_both_clients(void)
{
    uint32_t number = 0;
    const uint64_t nonce = exchangeToNumberPicker(number);

    switchTo(NODE_A, ownerA);
    testRouter->packets.clear();
    serviceMock->notes.clear();
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number);
    TEST_ASSERT_EQUAL(1, testRouter->packets.size());
    meshtastic_MeshPacket m3 = testRouter->packets.back();
    m3.from = NODE_A;
    m3.to = NODE_B;

    switchTo(NODE_B, ownerB);
    meshtastic_KeyVerification kv3 = decode(m3);
    TEST_ASSERT_TRUE(moduleB->handleReceivedProtobuf(m3, &kv3));

    const meshtastic_ClientNotification *initiator = nullptr, *responder = nullptr;
    for (const auto &n : serviceMock->notes) {
        if (n.which_payload_variant != meshtastic_ClientNotification_key_verification_final_tag)
            continue;
        if (n.payload_variant.key_verification_final.isSender)
            initiator = &n;
        else
            responder = &n;
    }
    TEST_ASSERT_NOT_NULL_MESSAGE(initiator, "the initiator's client must get the final prompt");
    TEST_ASSERT_NOT_NULL_MESSAGE(responder, "the responder's client must get the final prompt");

    const char *initiatorCode = initiator->payload_variant.key_verification_final.verification_characters;
    const char *responderCode = responder->payload_variant.key_verification_final.verification_characters;
    TEST_ASSERT_EQUAL_MESSAGE(9, strlen(initiatorCode), "the initiator's client must get the code to compare");
    TEST_ASSERT_EQUAL_MESSAGE(9, strlen(responderCode), "the responder's client must get the code to compare");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(initiatorCode, responderCode, "with the right keys, both sides show the same code");
    // Clients that show the notification text, such as the Android app, read the code from there.
    TEST_ASSERT_NOT_NULL(strstr(initiator->message, initiatorCode));
    TEST_ASSERT_NOT_NULL(strstr(responder->message, responderCode));
}

void test_handshake_wrong_number_does_not_verify(void)
{
    uint32_t number = 0;
    const uint64_t nonce = exchangeToNumberPicker(number);

    switchTo(NODE_A, ownerA);
    testRouter->packets.clear();
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number + 1);
    TEST_ASSERT_EQUAL(0, testRouter->packets.size());

    TEST_ASSERT_TRUE(admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce));
    TEST_ASSERT_FALSE_MESSAGE(verified(NODE_B), "a wrong security number must never commit the key");
}

// commitVerifiedRemoteNode() marks only the key the security number was computed over. An initiator
// that has no key for the responder compares the one carried in the reply, and a NodeInfo heard while
// the user is still on the final prompt can fill the empty key slot with a different key. Marking
// whatever key the slot then held let another channel member get their own key shown as verified
// under the responder's node number. The bootstrap test is the control: with no interference it
// commits exactly the compared key.
//
// Regression guarded: dropping the comparison against comparedKey fails the "replaced" test;
// leaving the empty slot unfilled fails the control's key check.
//
// Runs a handshake from NODE_A to the user's final prompt and returns the nonce for DO_VERIFY. With
// `bootstrap`, NODE_A holds no key for NODE_B and compares the one carried in the reply.
uint64_t handshakeToFinalPrompt(bool bootstrap)
{
    if (bootstrap)
        testNodeDB->getMeshNode(NODE_B)->public_key.size = 0;
    uint32_t number = 0;
    const uint64_t nonce = exchangeToNumberPicker(number);
    switchTo(NODE_A, ownerA);
    TEST_ASSERT_TRUE(admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number));
    return nonce;
}

// Runs a bootstrap handshake to the user's DO_VERIFY. With `replaced`, a NodeInfo for NODE_B carrying
// another key lands while the user decides.
void bootstrapToVerify(bool replaced)
{
    uint8_t otherPub[32], otherPriv[32];
    crypto->generateKeyPair(otherPub, otherPriv);
    const uint64_t nonce = handshakeToFinalPrompt(true);
    if (replaced) {
        meshtastic_NodeInfoLite *peer = testNodeDB->getMeshNode(NODE_B);
        peer->public_key.size = 32;
        memcpy(peer->public_key.bytes, otherPub, 32);
    }
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
}

// Takes NODE_B out of the hot store the way eviction does, without removeNodeByNum().
void dropHotRow(NodeNum n)
{
    for (size_t i = 0; i < testNodeDB->getNumMeshNodes(); i++) {
        if (testNodeDB->meshNodes->at(i).num != n)
            continue;
        testNodeDB->meshNodes->at(i) = testNodeDB->meshNodes->at(testNodeDB->numMeshNodes - 1);
        testNodeDB->meshNodes->at(--testNodeDB->numMeshNodes) = meshtastic_NodeInfoLite_init_zero;
        return;
    }
    TEST_FAIL_MESSAGE("no hot row to drop");
}

void test_handshake_bootstrap_verifies_the_compared_key(void)
{
    bootstrapToVerify(false);
    meshtastic_NodeInfoLite *peer = testNodeDB->getMeshNode(NODE_B);
    TEST_ASSERT_TRUE(verified(NODE_B));
    TEST_ASSERT_EQUAL(32, peer->public_key.size);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(ownerB.public_key.bytes, peer->public_key.bytes, 32,
                                     "the bootstrap must commit the compared key");
}

void test_handshake_does_not_verify_a_key_that_replaced_the_compared_one(void)
{
    bootstrapToVerify(true);
    TEST_ASSERT_FALSE_MESSAGE(verified(NODE_B), "a key the numbers were not computed over was marked verified");
}

// A confirmation still open when its peer's row goes away must not bring the row back, verified.
//
// Removal: removeNodeByNum() ends the session through KeyVerificationModule::forgetNode(). Without that,
// a bootstrap confirmation finds no row and its pending key, and recreates the node the user removed.
// Regression guarded: dropping the forgetNode() call from removeNodeByNum().
void test_handshake_confirmation_does_not_restore_a_removed_node(void)
{
    const uint64_t nonce = handshakeToFinalPrompt(true);
    testNodeDB->removeNodeByNum(NODE_B);
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_NULL_MESSAGE(testNodeDB->getMeshNode(NODE_B), "the removed node came back on confirmation");
}

// Any other loss of the row, here an eviction that kept nothing in the warm tier: a session that
// compared a key from an existing row has no pending key, and commitVerifiedRemoteNode() creates a row
// only from a pending key matching the compared one, as before the compared key was kept.
// Regression guarded: creating the missing row from the compared key alone.
void test_handshake_confirmation_does_not_recreate_a_vanished_row(void)
{
    const uint64_t nonce = handshakeToFinalPrompt(false);
    dropHotRow(NODE_B);
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_NULL_MESSAGE(testNodeDB->getMeshNode(NODE_B), "a row that went away mid-session was recreated");
}

// The same for a full NodeDB reset, after which traffic re-admits the peer without a key. resetNodes()
// ends the session, so the bootstrap's pending key cannot be put back into the successor row.
// Regression guarded: dropping the forgetNode() call from resetNodes().
void test_handshake_confirmation_does_not_restore_a_key_cleared_by_a_reset(void)
{
    const uint64_t nonce = handshakeToFinalPrompt(true);
    testNodeDB->resetNodes();
    testNodeDB->getOrCreateMeshNode(NODE_B);
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_FALSE_MESSAGE(verified(NODE_B), "a confirmation from before the reset verified the successor row");
    TEST_ASSERT_EQUAL_MESSAGE(0, testNodeDB->getMeshNode(NODE_B)->public_key.size, "the cleared key was put back");
}

// A session that compared a key from an existing row, whose row was then evicted and re-admitted
// without a key. Only a bootstrap session, holding the compared key as its pending key, may fill an
// empty slot, as only the pending key could before.
// Regression guarded: filling an empty slot from the compared key in any session.
void test_handshake_confirmation_does_not_fill_a_row_that_lost_its_key(void)
{
    const uint64_t nonce = handshakeToFinalPrompt(false);
    dropHotRow(NODE_B);
    testNodeDB->getOrCreateMeshNode(NODE_B);
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_FALSE_MESSAGE(verified(NODE_B), "a re-admitted row was given the compared key and verified");
    TEST_ASSERT_EQUAL_MESSAGE(0, testNodeDB->getMeshNode(NODE_B)->public_key.size,
                              "the compared key was put into the re-admitted row");
}

// The row was demoted to the warm tier during the session, and the warm copy holds another key (one
// written after the comparison, then evicted). Re-admission restores that key, and the comparison
// against comparedKey must see it rather than the compared key written over it.
// Regression guarded: recreating the row through commitRemoteKey(comparedKey), which restores the warm
// row and overwrites its key before anything compares it.
void test_handshake_does_not_verify_over_a_warm_row_with_another_key(void)
{
    uint8_t otherPub[32], otherPriv[32];
    crypto->generateKeyPair(otherPub, otherPriv);
    const uint64_t nonce = handshakeToFinalPrompt(true);
    dropHotRow(NODE_B);
    TEST_ASSERT_TRUE(testNodeDB->warmStore.absorb(NODE_B, 1, otherPub));
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    meshtastic_NodeInfoLite *peer = testNodeDB->getMeshNode(NODE_B);
    if (peer) {
        TEST_ASSERT_FALSE_MESSAGE(verified(NODE_B), "a key the numbers were not computed over was marked verified");
        TEST_ASSERT_EQUAL_MEMORY_MESSAGE(otherPub, peer->public_key.bytes, 32, "the warm row's key was overwritten");
    }
}

// The device screen confirms through commitVerifiedRemoteNode() alone, without the DO_VERIFY path's
// resetToIdle(). The session must still end there: a node left as currentRemoteNode would have its later
// removal or a NodeDB reset restart the remote-session cooldown, refusing the next request.
// Regression guarded: the commit setting IDLE without resetToIdle().
void test_handshake_screen_confirmation_ends_the_session(void)
{
    uint32_t number = 0;
    const uint64_t nonce = exchangeToNumberPicker(number);
    switchTo(NODE_A, ownerA);
    testRouter->packets.clear();
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number);
    TEST_ASSERT_EQUAL(1, testRouter->packets.size());
    meshtastic_MeshPacket m3 = testRouter->packets.back();
    m3.from = NODE_A;
    m3.to = NODE_B;

    switchTo(NODE_B, ownerB);
    meshtastic_KeyVerification kv3 = decode(m3);
    TEST_ASSERT_TRUE(moduleB->handleReceivedProtobuf(m3, &kv3));
    moduleB->commitVerifiedRemoteNode();
    TEST_ASSERT_TRUE(verified(NODE_A));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, moduleB->getCurrentRemoteNode(), "the confirmed session was left open");
}

// First contact: neither node holds the other's key. allocReply() then sends a 16-byte salted commitment in
// the hash2 field, handleReceivedProtobuf() sends the salt once the initiator's hash1 matches, and the
// initiator shows its final prompt once the salt matches the commitment. The steps are in
// KeyVerificationModule.h.
//
// Why: both users must reach the final prompt only after each node has confirmed the same number, in this order.
//
// Regressions guarded: the plain hash2 form in a first-contact reply; the salt sent without a matching hash1;
// the initiator prompting without a matching salt; a session that continues after a mismatch.
//
// crypto holds one pending key and both roles share it here, so a test hands it over when it switches role.
uint64_t firstContactToNumberPicker(uint32_t &securityNumber)
{
    testNodeDB->getMeshNode(NODE_A)->public_key.size = 0;
    testNodeDB->getMeshNode(NODE_B)->public_key.size = 0;
    return exchangeToNumberPicker(securityNumber);
}

// The initiator's user enters `number`; returns the hash1 packet that goes to NODE_B.
meshtastic_MeshPacket enterNumber(uint64_t nonce, uint32_t number)
{
    switchTo(NODE_A, ownerA);
    testRouter->packets.clear();
    serviceMock->notes.clear();
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number);
    TEST_ASSERT_EQUAL(1, testRouter->packets.size());
    meshtastic_MeshPacket m3 = testRouter->packets.back();
    testRouter->packets.clear();
    m3.from = NODE_A;
    m3.to = NODE_B;
    TEST_ASSERT_TRUE(m3.pki_encrypted);
    return m3;
}

size_t finalPrompts()
{
    size_t n = 0;
    for (const auto &note : serviceMock->notes)
        n += note.which_payload_variant == meshtastic_ClientNotification_key_verification_final_tag;
    return n;
}

// hash1 as both nodes compute it for a given number.
void hash1For(uint32_t number, uint64_t nonce, uint8_t *out)
{
    const NodeNum a = NODE_A, b = NODE_B;
    SHA256 h;
    h.update(&number, sizeof(number));
    h.update(&nonce, sizeof(nonce));
    h.update(&a, sizeof(a));
    h.update(&b, sizeof(b));
    h.update(ownerA.public_key.bytes, 32);
    h.update(ownerB.public_key.bytes, 32);
    h.finalize(out, 32);
}

void test_first_contact_reply_uses_the_salted_form(void)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    TEST_ASSERT_EQUAL_MESSAGE(16, lastReply.hash2.size, "a first-contact reply carries the 16-byte form");

    // None of the unsalted forms.
    uint8_t h1[32], h2[32];
    hash1For(number, nonce, h1);
    SHA256 h;
    h.update(&nonce, sizeof(nonce));
    h.update(h1, 32);
    h.finalize(h2, 32);
    TEST_ASSERT_TRUE(memcmp(h2, lastReply.hash2.bytes, 16) != 0);
    TEST_ASSERT_TRUE(memcmp(h1, lastReply.hash2.bytes, 16) != 0);
    const uint8_t noSalt[16] = {0};
    h.reset();
    h.update(&nonce, sizeof(nonce));
    h.update(noSalt, 16);
    h.update(h1, 32);
    h.finalize(h2, 32);
    TEST_ASSERT_TRUE_MESSAGE(memcmp(h2, lastReply.hash2.bytes, 16) != 0, "the commitment must be salted");
}

// Released firmware understands only hash2, so a node whose key is already held must still get it.
void test_known_peer_still_gets_hash2(void)
{
    uint32_t number = 0;
    const uint64_t nonce = exchangeToNumberPicker(number);
    TEST_ASSERT_EQUAL(32, lastReply.hash2.size);

    // Compared with values computed here: both roles share one hash function in the module, so a changed
    // input order would still agree with itself and fail only against released firmware.
    uint8_t h1[32], h2[32];
    hash1For(number, nonce, h1);
    SHA256 h;
    h.update(&nonce, sizeof(nonce));
    h.update(h1, 32);
    h.finalize(h2, 32);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(h2, lastReply.hash2.bytes, 32, "hash2 differs from released firmware");
    const meshtastic_KeyVerification kv3 = decode(enterNumber(nonce, number));
    TEST_ASSERT_EQUAL(32, kv3.hash1.size);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(h1, kv3.hash1.bytes, 32, "hash1 differs from released firmware");
}

void test_first_contact_right_number_marks_both_sides_verified(void)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    const meshtastic_MeshPacket m3 = enterNumber(nonce, number);
    TEST_ASSERT_EQUAL_MESSAGE(0, finalPrompts(), "the initiator must not prompt before the reveal");

    switchTo(NODE_B, ownerB);
    meshtastic_KeyVerification kv3 = decode(m3);
    TEST_ASSERT_TRUE(moduleB->handleReceivedProtobuf(m3, &kv3));
    TEST_ASSERT_EQUAL_MESSAGE(1, finalPrompts(), "the responder prompts once hash1 matches");
    TEST_ASSERT_EQUAL_MESSAGE(1, testRouter->packets.size(), "the responder must reveal its salt");
    meshtastic_MeshPacket m4 = testRouter->packets.back();
    TEST_ASSERT_TRUE_MESSAGE(m4.pki_encrypted, "the salt is sent over PKI");
    TEST_ASSERT_EQUAL(NODE_A, m4.to);
    m4.from = NODE_B;

    switchTo(NODE_A, ownerA);
    meshtastic_KeyVerification kv4 = decode(m4);
    TEST_ASSERT_TRUE(moduleA->handleReceivedProtobuf(m4, &kv4));
    TEST_ASSERT_EQUAL_MESSAGE(2, finalPrompts(), "the initiator prompts once the commitment opens");
    TEST_ASSERT_EQUAL(3, serviceMock->notes.size()); // [0] is the initiator's "waiting" notification
    const auto &toB = serviceMock->notes[1].payload_variant.key_verification_final;
    const auto &toA = serviceMock->notes[2].payload_variant.key_verification_final;
    TEST_ASSERT_EQUAL_STRING(toB.verification_characters, toA.verification_characters);

    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_TRUE(verified(NODE_B));
    TEST_ASSERT_EQUAL_MEMORY(ownerB.public_key.bytes, testNodeDB->getMeshNode(NODE_B)->public_key.bytes, 32);

    switchTo(NODE_B, ownerB);
    crypto->setPendingPublicKey(NODE_A, ownerA.public_key.bytes);
    admin(moduleB, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_TRUE(verified(NODE_A));
    TEST_ASSERT_EQUAL_MEMORY(ownerA.public_key.bytes, testNodeDB->getMeshNode(NODE_A)->public_key.bytes, 32);
}

// A mismatch ends the session: nothing later in it is answered or confirmed.
void test_first_contact_wrong_number_ends_the_session(void)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    const meshtastic_MeshPacket m3 = enterNumber(nonce, number == 1 ? 2 : number - 1);

    switchTo(NODE_B, ownerB);
    meshtastic_KeyVerification kv3 = decode(m3);
    moduleB->handleReceivedProtobuf(m3, &kv3);
    TEST_ASSERT_EQUAL_MESSAGE(0, testRouter->packets.size(), "no salt for a hash1 that does not match");

    hash1For(number, nonce, kv3.hash1.bytes); // the matching hash1, after the session ended
    moduleB->handleReceivedProtobuf(m3, &kv3);
    TEST_ASSERT_EQUAL_MESSAGE(0, finalPrompts(), "the ended session must not continue");
    TEST_ASSERT_EQUAL(0, testRouter->packets.size());
    crypto->setPendingPublicKey(NODE_A, ownerA.public_key.bytes);
    admin(moduleB, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_FALSE(verified(NODE_A));
}

// A client takes an ack for a number with no notification before it as "wrong number", but in a first
// contact only the peer can tell. The handler returns before the ack is queued, so a notification raised
// inside it reaches the client first; reply_id ties it to the client's packet.
// Regression guarded: entering AWAITING_REVEAL without telling the client.
void test_first_contact_number_tells_the_client_it_is_waiting(void)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    switchTo(NODE_A, ownerA);
    testRouter->packets.clear();
    serviceMock->notes.clear();
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number, 0x1234);
    TEST_ASSERT_EQUAL(1, serviceMock->notes.size());
    TEST_ASSERT_TRUE(serviceMock->notes[0].has_reply_id);
    TEST_ASSERT_EQUAL_UINT32(0x1234, serviceMock->notes[0].reply_id);
    TEST_ASSERT_EQUAL_MESSAGE(0, serviceMock->notes[0].which_payload_variant, "it is not a prompt");
}

// A number the router refused was never sent: do not claim to be waiting, and let the user enter it again.
void test_first_contact_unsent_number_can_be_entered_again(void)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    switchTo(NODE_A, ownerA);
    testRouter->packets.clear();
    serviceMock->notes.clear();
    testRouter->sendResult = ERRNO_DISABLED;
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number);
    TEST_ASSERT_EQUAL_MESSAGE(0, serviceMock->notes.size(), "nothing was sent, so nothing is awaited");
    testRouter->sendResult = ERRNO_OK;
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_PROVIDE_SECURITY_NUMBER, nonce, number);
    TEST_ASSERT_EQUAL_MESSAGE(1, testRouter->packets.size(), "the second try must be sent");
    TEST_ASSERT_EQUAL(1, serviceMock->notes.size());
}

// A request the router refused can get no reply, so it must not hold the only session slot.
// Regression guarded: sendInitialRequest() dropping sendToMesh()'s result.
void test_handshake_unsent_request_leaves_the_slot_free(void)
{
    switchTo(NODE_A, ownerA);
    testRouter->sendResult = ERRNO_DISABLED;
    TEST_ASSERT_FALSE(moduleA->sendInitialRequest(NODE_B));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, moduleA->getCurrentRemoteNode(), "the session must end");
    testRouter->sendResult = ERRNO_OK;
    TEST_ASSERT_TRUE_MESSAGE(moduleA->sendInitialRequest(NODE_B), "the next try must not be blocked");
}

// A held key is checked on this node, so its answer is the final prompt alone, as before.
void test_known_peer_number_sends_no_waiting_notification(void)
{
    uint32_t number = 0;
    const uint64_t nonce = exchangeToNumberPicker(number);
    enterNumber(nonce, number);
    TEST_ASSERT_EQUAL(1, serviceMock->notes.size());
    TEST_ASSERT_EQUAL_MESSAGE(1, finalPrompts(), "only the final prompt");
}

// If the responder cannot send its salt, the initiator can never finish, so the responder must not either.
// Regression guarded: prompting or confirming on the responder after sendReveal() failed.
void test_first_contact_failed_reveal_ends_the_session(void)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    const meshtastic_MeshPacket m3 = enterNumber(nonce, number);

    switchTo(NODE_B, ownerB);
    crypto->setPendingPublicKey(NODE_A, ownerA.public_key.bytes);
    moduleB->failReveal = true;
    meshtastic_KeyVerification kv3 = decode(m3);
    TEST_ASSERT_TRUE(moduleB->handleReceivedProtobuf(m3, &kv3));
    TEST_ASSERT_EQUAL_MESSAGE(0, finalPrompts(), "no final prompt when the salt was not sent");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, moduleB->getCurrentRemoteNode(), "the session must end");
    crypto->setPendingPublicKey(NODE_A, ownerA.public_key.bytes);
    admin(moduleB, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_FALSE(verified(NODE_A));
}

// Deliver the matching hash1 to the responder while its router answers every send with `result`.
static void deliverHash1WithSendResult(ErrorCode result)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    const meshtastic_MeshPacket m3 = enterNumber(nonce, number);

    switchTo(NODE_B, ownerB);
    crypto->setPendingPublicKey(NODE_A, ownerA.public_key.bytes);
    testRouter->sendResult = result;
    meshtastic_KeyVerification kv3 = decode(m3);
    TEST_ASSERT_TRUE(moduleB->handleReceivedProtobuf(m3, &kv3));
}

// A salt the router refused was released unsent, so it ends the session like a failed allocation.
// Regression guarded: sendReveal() dropping sendToMesh()'s result.
void test_first_contact_rejected_reveal_ends_the_session(void)
{
    deliverHash1WithSendResult(ERRNO_DISABLED);
    TEST_ASSERT_EQUAL_MESSAGE(0, finalPrompts(), "no final prompt when the router refused the salt");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, moduleB->getCurrentRemoteNode(), "the session must end");
}

// ERRNO_SHOULD_RELEASE means accepted (MeshService.h), so the session goes on.
// Regression guarded: accepting only ERRNO_OK.
void test_first_contact_should_release_counts_as_sent(void)
{
    deliverHash1WithSendResult(ERRNO_SHOULD_RELEASE);
    TEST_ASSERT_EQUAL_MESSAGE(1, finalPrompts(), "an accepted send must reach the final prompt");
    TEST_ASSERT_EQUAL_UINT32(NODE_A, moduleB->getCurrentRemoteNode());
}

// The initiator refuses a salt that does not match the commitment from the reply.
void test_first_contact_mismatched_salt_is_refused(void)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    enterNumber(nonce, number);

    meshtastic_MeshPacket m4 = meshtastic_MeshPacket_init_zero;
    m4.from = NODE_B;
    m4.to = NODE_A;
    m4.pki_encrypted = true;
    meshtastic_KeyVerification kv4 = meshtastic_KeyVerification_init_zero;
    kv4.nonce = nonce;
    kv4.hash2.size = 16;
    memset(kv4.hash2.bytes, 0x5a, 16);
    moduleA->handleReceivedProtobuf(m4, &kv4);
    TEST_ASSERT_EQUAL_MESSAGE(0, finalPrompts(), "no final prompt for a mismatched salt");
    crypto->setPendingPublicKey(NODE_B, ownerB.public_key.bytes);
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_FALSE(verified(NODE_B));
}

// While the initiator still waits for the reveal, a client's DO_VERIFY has nothing to confirm.
void test_first_contact_cannot_be_confirmed_before_the_reveal(void)
{
    uint32_t number = 0;
    const uint64_t nonce = firstContactToNumberPicker(number);
    enterNumber(nonce, number);
    admin(moduleA, meshtastic_KeyVerificationAdmin_MessageType_DO_VERIFY, nonce);
    TEST_ASSERT_FALSE(verified(NODE_B));
}

void test_handshake_timeout_returns_to_idle(void)
{
    Time::setTestMillis(100000); // sessionStartedMs and the timeout check both read this clock
    startHandshake();

    switchTo(NODE_A, ownerA);
    TEST_ASSERT_FALSE_MESSAGE(moduleA->sendInitialRequest(NODE_B), "a live session must refuse a second request");

    // The hard cap is millis()-based; 61 s only exercises the RTC-seconds path, which native getTime()
    // does not necessarily follow.
    Time::advanceTestMillis(180000 + 1000);
    TEST_ASSERT_TRUE_MESSAGE(moduleA->sendInitialRequest(NODE_B), "an expired session must return to IDLE and allow a new one");
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_handshake_right_number_marks_both_sides_verified);
    RUN_TEST(test_handshake_final_code_reaches_both_clients);
    RUN_TEST(test_handshake_wrong_number_does_not_verify);
    RUN_TEST(test_handshake_bootstrap_verifies_the_compared_key);
    RUN_TEST(test_handshake_does_not_verify_a_key_that_replaced_the_compared_one);
    RUN_TEST(test_handshake_confirmation_does_not_restore_a_removed_node);
    RUN_TEST(test_handshake_confirmation_does_not_recreate_a_vanished_row);
    RUN_TEST(test_handshake_confirmation_does_not_restore_a_key_cleared_by_a_reset);
    RUN_TEST(test_handshake_confirmation_does_not_fill_a_row_that_lost_its_key);
    RUN_TEST(test_handshake_does_not_verify_over_a_warm_row_with_another_key);
    RUN_TEST(test_handshake_screen_confirmation_ends_the_session);
    RUN_TEST(test_first_contact_reply_uses_the_salted_form);
    RUN_TEST(test_known_peer_still_gets_hash2);
    RUN_TEST(test_first_contact_right_number_marks_both_sides_verified);
    RUN_TEST(test_first_contact_wrong_number_ends_the_session);
    RUN_TEST(test_first_contact_number_tells_the_client_it_is_waiting);
    RUN_TEST(test_first_contact_unsent_number_can_be_entered_again);
    RUN_TEST(test_known_peer_number_sends_no_waiting_notification);
    RUN_TEST(test_handshake_unsent_request_leaves_the_slot_free);
    RUN_TEST(test_first_contact_mismatched_salt_is_refused);
    RUN_TEST(test_first_contact_failed_reveal_ends_the_session);
    RUN_TEST(test_first_contact_rejected_reveal_ends_the_session);
    RUN_TEST(test_first_contact_should_release_counts_as_sent);
    RUN_TEST(test_first_contact_cannot_be_confirmed_before_the_reveal);
    RUN_TEST(test_handshake_timeout_returns_to_idle);
    exit(UNITY_END());
}

void loop() {}

#else

void setUp(void) {}
void tearDown(void) {}
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}
void loop() {}

#endif
