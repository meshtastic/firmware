// What this node carries for other nodes, per DeviceConfig.rebroadcast_mode - the one knob that
// governs relaying, for packets it can read and for packets it cannot (a PKI unicast between two
// other nodes, a channel it does not hold). The signature policy plays no part here and is varied
// across the cases to prove it. Each expected outcome is a contract, and the assertion messages
// say what breaks if it is not met.
//
//   opaque, per mode   ALL / ALL_SKIP_DECODING / CORE_PORTNUMS_ONLY carry; KNOWN_ONLY and LOCAL_ONLY
//                      carry a PKI-shaped unicast with one known party, and nothing else - not a
//                      unicast between two strangers, not an unreadable broadcast; NONE carries
//                      nothing. Both directions are load-bearing: dropping the modes from
//                      relayOpaquePacket()'s list fails the known-party cases, and dropping the
//                      identity/PKI-shape qualifier fails the stranger and foreign-mesh cases.
//   licensed node      never carries ciphertext; carries plaintext unless a party is known unlicensed
//   header gates       hop_limit 0, id 0, someone else's next_hop, CLIENT_MUTE each stop a relay
//   next_hop on relay  an opaque unicast that names us as next_hop goes on naming no next hop, set in
//                      NextHopRouter::relayOpaquePacket(). A frame we cannot read gets no per-hop retry
//                      from us, so from here it floods rather than follow a route. Sent on still naming
//                      us, the relay after us refuses it (the gate above) while the sender, having
//                      overheard our copy, has stopped retrying: once a sender has learned a first hop,
//                      its direct messages die one hop past it on any path of three hops or more.
//   relayed payload    a frame we can read is relayed with the ciphertext it arrived with, through
//                      Router::useReceivedPayload() and Router::ReceivedFrameScope, on first receipt
//                      and on an upgraded copy. Re-encoding the decoded copy instead drops any field
//                      this build does not know and changes the frame on the air, so the frames here
//                      carry one: a relay that re-encodes fails on size and bytes.
//
// The harness builds real PKI frames, so the suite runs only where PKI is compiled in.

#include "MeshTypes.h" // BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA)

// Inside the guard: the harness builds real PKI frames through CryptoEngine entry points that a
// PKI-excluded build does not declare.
#include "support/AuthPipelineHarness.h"

void setUp(void)
{
    pipelineHarnessSetUp();
}

void tearDown(void)
{
    pipelineHarnessTearDown();
}

// Remote admin from the operator's node to a node behind us, both of them known to us. This is
// what a router in the field does all day. Anyone who makes this assertion fail in any mode but
// NONE is turning a stock ROUTER (whose default is CORE_PORTNUMS_ONLY) into a black hole for
// remote administration, direct messages and key verification, and owes an explanation for it.
void test_remote_admin_between_other_nodes_relays_in_every_mode(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    mockNodeDB->addNode(ADMIN_NODE);
    mockNodeDB->setPublicKey(ADMIN_NODE, admin.pub);
    mockNodeDB->markHasUser(ADMIN_NODE);
    mockNodeDB->addNode(TARGET_NODE);
    mockNodeDB->setPublicKey(TARGET_NODE, target.pub);
    mockNodeDB->markHasUser(TARGET_NODE);
    const meshtastic_MeshPacket adminPacket =
        makePkiUnicastBetween(admin, target, meshtastic_PortNum_ADMIN_APP, 0xADA10001, /*wantAck=*/true);

    // Sanity: the frame really is opaque to us, not merely undecodable.
    meshtastic_MeshPacket probe = adminPacket;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::OPAQUE_RELAY_ONLY), static_cast<int>(passesRoutingAuthGate(&probe)));

    for (const auto mode : ALL_MODES) {
        const bool expect = mode != meshtastic_Config_DeviceConfig_RebroadcastMode_NONE;
        assertOpaqueRelay(adminPacket, mode, expect,
                          expect ? "a relay must carry remote admin it cannot read - justify any change to this"
                                 : "NONE relays nothing");
    }
    // NodeDB is untouched by all of it: no last_heard, no new entries.
    TEST_ASSERT_EQUAL(0, mockNodeDB->getMeshNode(ADMIN_NODE)->last_heard);
}

// The same admin packet between two nodes we have never heard of. Modes that key on identity
// (KNOWN_ONLY, LOCAL_ONLY) decline; the port-based and unconditional modes still carry it.
void test_pki_unicast_between_strangers_relays_unless_mode_needs_identity(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    const meshtastic_MeshPacket p = makePkiUnicastBetween(admin, target, meshtastic_PortNum_ADMIN_APP, 0xADA20002);

    for (const auto mode : ALL_MODES) {
        const bool needsIdentity = IS_ONE_OF(mode, meshtastic_Config_DeviceConfig_RebroadcastMode_KNOWN_ONLY,
                                             meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY);
        const bool expect = mode != meshtastic_Config_DeviceConfig_RebroadcastMode_NONE && !needsIdentity;
        assertOpaqueRelay(p, mode, expect,
                          expect ? "a PKI unicast between strangers is still carried by a port- or unconditional-mode relay"
                                 : "this mode only carries PKI traffic with a party we know");
    }
}

// One party known is enough for KNOWN_ONLY / LOCAL_ONLY. The known party is the destination here,
// so the sender is a stranger and KNOWN_ONLY's decode short-circuit fires; the packet must still
// reach the relay decision.
void test_known_destination_satisfies_known_only_and_local_only(void)
{
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    mockNodeDB->addNode(TARGET_NODE);
    mockNodeDB->setPublicKey(TARGET_NODE, target.pub);
    mockNodeDB->markHasUser(TARGET_NODE);
    const meshtastic_MeshPacket p = makePkiUnicastBetween(admin, target, meshtastic_PortNum_TEXT_MESSAGE_APP, 0xADA30003);

    assertOpaqueRelay(p, meshtastic_Config_DeviceConfig_RebroadcastMode_KNOWN_ONLY, true,
                      "KNOWN_ONLY carries a PKI unicast to a node we know, whoever sent it");
    assertOpaqueRelay(p, meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY, true,
                      "LOCAL_ONLY carries a PKI unicast to a node we know, whoever sent it");
}

// The mirror of the case above, and the only one that makes the `from` half of the identity test do
// any work: a known SENDER, a destination we have never heard of. A qualifier rewritten to consult
// only p->to passes every other case in this suite and fails this one.
void test_known_source_satisfies_known_only_and_local_only(void)
{
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    mockNodeDB->addNode(ADMIN_NODE);
    mockNodeDB->setPublicKey(ADMIN_NODE, admin.pub);
    mockNodeDB->markHasUser(ADMIN_NODE); // the sender is known; the destination is not in the DB at all
    const meshtastic_MeshPacket p = makePkiUnicastBetween(admin, target, meshtastic_PortNum_TEXT_MESSAGE_APP, 0xADA30013);

    assertOpaqueRelay(p, meshtastic_Config_DeviceConfig_RebroadcastMode_KNOWN_ONLY, true,
                      "KNOWN_ONLY carries a PKI unicast from a node we know, whoever it is addressed to");
    assertOpaqueRelay(p, meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY, true,
                      "LOCAL_ONLY carries a PKI unicast from a node we know, whoever it is addressed to");
}

// The only case that makes the channel-0 half do any work. A unicast on a channel hash we do not
// hold is not PKI - it is someone else's channel traffic, addressed - so these modes decline it even
// though a party is known. The broadcast case cannot pin this: !isBroadcast() already rejects that.
void test_known_party_on_a_foreign_channel_is_declined(void)
{
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    mockNodeDB->addNode(TARGET_NODE);
    mockNodeDB->setPublicKey(TARGET_NODE, target.pub);
    mockNodeDB->markHasUser(TARGET_NODE);
    meshtastic_MeshPacket p = makePkiUnicastBetween(admin, target, meshtastic_PortNum_TEXT_MESSAGE_APP, 0xADA30023);
    p.channel = 0x2B; // a channel hash we do not hold, so nothing about this frame says PKI

    assertOpaqueRelay(p, meshtastic_Config_DeviceConfig_RebroadcastMode_KNOWN_ONLY, false,
                      "KNOWN_ONLY declines an addressed frame on a foreign channel, known party or not");
    assertOpaqueRelay(p, meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY, false,
                      "LOCAL_ONLY declines an addressed frame on a foreign channel, known party or not");
}

// An opaque *broadcast* (a channel we do not hold) is not PKI-shaped. CORE relays it - the
// port list cannot apply to a packet with no readable port - and only KNOWN/LOCAL/NONE decline.
void test_unknown_channel_broadcast_relays_in_core_portnums_only(void)
{
    const meshtastic_MeshPacket foreign = makeUnknownChannelBroadcast(0xADA40004);
    for (const auto mode : ALL_MODES) {
        const bool expect = IS_ONE_OF(mode, meshtastic_Config_DeviceConfig_RebroadcastMode_ALL,
                                      meshtastic_Config_DeviceConfig_RebroadcastMode_ALL_SKIP_DECODING,
                                      meshtastic_Config_DeviceConfig_RebroadcastMode_CORE_PORTNUMS_ONLY);
        pipelineRadio->reset();
        config.device.rebroadcast_mode = mode;
        meshtastic_MeshPacket copy = foreign;
        copy.id += (uint32_t)mode;
        runPipelineIngress(copy);
        while (meshtastic_MeshPacket *queued = pipelineService->getForPhone()) // phone delivery: test_packet_signing C22
            packetPool.release(queued);
        char msg[120];
        snprintf(msg, sizeof(msg), "%s: %s", modeName(mode),
                 expect ? "an unreadable broadcast is carried" : "an unreadable broadcast is not PKI-shaped, so declined");
        TEST_ASSERT_EQUAL_MESSAGE(expect ? 1 : 0, pipelineRadio->sendCalls, msg);
        TEST_ASSERT_FALSE(pipelineRouter->historyContains(&copy));
    }
}

// A licensed (ham) node must not relay traffic it cannot read - encryption is not permitted
// on its band, and it cannot tell what it is carrying. Every mode, no exceptions; its own inbound
// handling (phone delivery) is unaffected because that is about what was sent *to* it.
void test_licensed_node_never_relays_opaque_traffic(void)
{
    owner.is_licensed = true;
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    mockNodeDB->addNode(ADMIN_NODE);
    mockNodeDB->markLicenseStatus(ADMIN_NODE, true);
    mockNodeDB->addNode(TARGET_NODE);
    mockNodeDB->markLicenseStatus(TARGET_NODE, true);
    const meshtastic_MeshPacket p = makePkiUnicastBetween(admin, target, meshtastic_PortNum_ADMIN_APP, 0xADAB000B);
    for (const auto mode : ALL_MODES)
        assertOpaqueRelay(p, mode, false, "a licensed node does not carry ciphertext, whoever the parties are");

    const meshtastic_MeshPacket foreign = makeUnknownChannelBroadcast(0xADAB001B);
    for (const auto mode : ALL_MODES) {
        pipelineRadio->reset();
        config.device.rebroadcast_mode = mode;
        meshtastic_MeshPacket copy = foreign;
        copy.id += (uint32_t)mode;
        runPipelineIngress(copy);
        drainPhoneQueue();
        TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRadio->sendCalls, "a licensed node does not carry an unreadable broadcast either");
    }
}

// What a licensed node does with traffic it *can* read: it will not relay for a party it knows to
// be unlicensed, in either direction; a licensed or unknown party is carried (RoutingModule).
void test_licensed_node_relays_decoded_unless_a_party_is_known_unlicensed(void)
{
    owner.is_licensed = true;
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    constexpr NodeNum LICENSED_PEER = 0x0E0E0E0E, UNLICENSED_PEER = 0x0F0F0F0F, UNKNOWN_PEER = 0x01010101;
    mockNodeDB->addNode(LICENSED_PEER);
    mockNodeDB->markLicenseStatus(LICENSED_PEER, true);
    mockNodeDB->addNode(UNLICENSED_PEER);
    mockNodeDB->markLicenseStatus(UNLICENSED_PEER, false);

    struct Case {
        NodeNum from, to;
        bool relayed;
        const char *why;
    } cases[] = {
        {LICENSED_PEER, NODENUM_BROADCAST, true, "broadcast from a licensed peer is carried"},
        {UNKNOWN_PEER, NODENUM_BROADCAST, true, "broadcast from a peer of unknown status is carried"},
        {UNLICENSED_PEER, NODENUM_BROADCAST, false, "broadcast from a known-unlicensed peer is not carried"},
        {LICENSED_PEER, UNLICENSED_PEER, false, "unicast to a known-unlicensed peer is not carried"},
        {LICENSED_PEER, UNKNOWN_PEER, true, "unicast to a peer of unknown status is carried"},
    };
    uint32_t n = 0;
    for (const auto &c : cases) {
        pipelineRadio->reset();
        pipelineRouting->reset();
        const meshtastic_MeshPacket p = makeChannelBroadcastFrom(c.from, c.to, 0xADAC0100 + ++n);
        runPipelineIngress(p);
        drainPhoneQueue();
        TEST_ASSERT_EQUAL_MESSAGE(c.relayed ? 1 : 0, pipelineRadio->sendCalls, c.why);
    }
}

// The header gates on the opaque path that never changed and must not: a spent hop budget, an
// id of 0, a next_hop naming someone else, and the CLIENT_MUTE role each stop a relay on their own.
void test_opaque_relay_header_gates_hold(void)
{
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    const meshtastic_MeshPacket base = makePkiUnicastBetween(admin, target, meshtastic_PortNum_ADMIN_APP, 0xADAD000D);
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;

    meshtastic_MeshPacket spent = base;
    spent.hop_limit = 0;
    runPipelineIngress(spent);
    TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRadio->sendCalls, "hop_limit 0: nothing left to spend");

    pipelineRadio->reset();
    meshtastic_MeshPacket noId = base;
    noId.id = 0;
    runPipelineIngress(noId);
    TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRadio->sendCalls, "id 0 cannot be deduplicated, so it is never relayed");

    pipelineRadio->reset();
    meshtastic_MeshPacket notOurHop = base;
    notOurHop.id++;
    notOurHop.next_hop = (uint8_t)(nodeDB->getLastByteOfNodeNum(LOCAL_NODE) ^ 0x01);
    runPipelineIngress(notOurHop);
    TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRadio->sendCalls, "next_hop names another relay");

    pipelineRadio->reset();
    meshtastic_MeshPacket ourHop = base;
    ourHop.id += 2;
    ourHop.next_hop = nodeDB->getLastByteOfNodeNum(LOCAL_NODE);
    runPipelineIngress(ourHop);
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "next_hop names us");

    pipelineRadio->reset();
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE;
    meshtastic_MeshPacket muted = base;
    muted.id += 3;
    runPipelineIngress(muted);
    TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRadio->sendCalls, "CLIENT_MUTE relays nothing, opaque included");
}

// The sender has learned us as its first hop, so its direct message arrives naming us. The copy we
// put on the air must not go on naming us: that is a next_hop no relay after us answers to.
void test_opaque_unicast_naming_us_as_next_hop_is_sent_on_without_one(void)
{
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    meshtastic_MeshPacket p =
        makePkiUnicastBetween(admin, target, meshtastic_PortNum_TEXT_MESSAGE_APP, 0xADB10001, /*wantAck=*/true);
    p.next_hop = nodeDB->getLastByteOfNodeNum(LOCAL_NODE);

    runPipelineIngress(p);
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "an opaque unicast naming us as next_hop is carried");
    const meshtastic_MeshPacket *sent = pipelineRadio->lastSent();
    TEST_ASSERT_NOT_NULL(sent);
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(NO_NEXT_HOP_PREFERENCE, sent->next_hop,
                                   "the copy we send names no next hop; still naming us, no relay after us carries it");
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(nodeDB->getLastByteOfNodeNum(LOCAL_NODE), sent->relay_node, "and it names us as relayer");
}

// The same contract end to end, over three hops: sender, us, the relay after us, destination. That
// second relay is this router under another node number with nothing remembered, so all that
// reaches it from the first is the frame that went on the air.
void test_opaque_unicast_is_carried_by_the_relay_after_its_next_hop(void)
{
    constexpr NodeNum RELAY_AFTER_US = 0x1A1A1A1A;
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    meshtastic_MeshPacket p =
        makePkiUnicastBetween(admin, target, meshtastic_PortNum_TEXT_MESSAGE_APP, 0xADB20002, /*wantAck=*/true);
    p.hop_limit = 3;
    p.hop_start = 3;
    p.next_hop = nodeDB->getLastByteOfNodeNum(LOCAL_NODE);

    runPipelineIngress(p);
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "the named next hop carries the frame");
    const meshtastic_MeshPacket onAir = *pipelineRadio->lastSent();
    TEST_ASSERT_EQUAL_MESSAGE(2, onAir.hop_limit, "one hop spent, two left for the relays after us");

    myNodeInfo.my_node_num = RELAY_AFTER_US;
    pipelineRouter->clearOpaqueSeen();
    pipelineRadio->reset();
    runPipelineIngress(onAir);
    const uint32_t carriedOn = pipelineRadio->sendCalls;
    myNodeInfo.my_node_num = LOCAL_NODE; // before asserting, so a failure does not leave the next case another identity
    TEST_ASSERT_EQUAL_MESSAGE(1, carriedOn, "the relay after us carries our copy on toward the destination");
}

// Hearing the same frame again is not a reason to carry it again - except from the originator, which
// only retransmits because it heard no rebroadcast of ours, and not even then while ours is queued.
void test_opaque_relay_carries_a_frame_once_unless_the_originator_repeats_it(void)
{
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    const meshtastic_MeshPacket base = makePkiUnicastBetween(admin, target, meshtastic_PortNum_ADMIN_APP, 0xADAE000E);
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;

    runPipelineIngress(base);
    runPipelineIngress(makeRelayedCopy(base));
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sentCountFor(ADMIN_NODE, base.id),
                              "a neighbour's rebroadcast of a frame we carried is not carried again");

    meshtastic_MeshPacket retx = base;
    retx.hop_limit = retx.hop_start;
    runPipelineIngress(retx);
    TEST_ASSERT_EQUAL_MESSAGE(2, pipelineRadio->sentCountFor(ADMIN_NODE, base.id),
                              "the originator's own retransmission is carried again");

    // A third case - our own queued copy suppressing the repeat - needs relayOpaquePacket() to
    // consult the TX queue, which it does not do. Not this change's to add.
}

// None of the above depends on packet_signature_policy: the remote-admin case ran STRICT, the
// strangers case COMPATIBLE. Here the same admin packet goes under every policy in turn.
void test_relay_decision_ignores_signature_policy(void)
{
    const RelayIdentity admin = makeIdentity(ADMIN_NODE);
    const RelayIdentity target = makeIdentity(TARGET_NODE);
    const meshtastic_MeshPacket p = makePkiUnicastBetween(admin, target, meshtastic_PortNum_ADMIN_APP, 0xADAA000A);
    const meshtastic_Config_SecurityConfig_PacketSignaturePolicy policies[] = {
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE,
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_BALANCED,
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT,
    };
    uint32_t salt = 0;
    for (const auto policy : policies) {
        setPolicy(policy);
        meshtastic_MeshPacket copy = p;
        copy.id += 0x100 * ++salt;
        assertOpaqueRelay(copy, meshtastic_Config_DeviceConfig_RebroadcastMode_CORE_PORTNUMS_ONLY, true,
                          "the signature policy governs what we admit, not what we carry");
    }
}

// A readable channel frame whose plaintext ends in field 15, which meshtastic_Data does not define:
// what a newer sender's frame looks like to this build. Decoding skips the field; re-encoding the
// decoded Data would leave it out.
static meshtastic_MeshPacket makeChannelFrameWithUnknownField(NodeNum from, NodeNum to, PacketId id)
{
    meshtastic_MeshPacket p = makeDecoded(from, to, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    p.id = id;
    p.hop_limit = 2;
    p.hop_start = 3;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;

    uint8_t plain[MAX_LORA_PAYLOAD_LEN + 1] = {};
    size_t plainSize = pb_encode_to_bytes(plain, sizeof(plain), &meshtastic_Data_msg, &p.decoded);
    TEST_ASSERT_GREATER_THAN(0, plainSize);
    plain[plainSize++] = (15 << 3) | 0; // field 15, varint
    plain[plainSize++] = 0x01;

    const int16_t hash = channels.setActiveByIndex(p.channel);
    TEST_ASSERT_GREATER_OR_EQUAL(0, hash);
    crypto->encryptPacket(p.from, p.id, plainSize, plain);
    memcpy(p.encrypted.bytes, plain, plainSize);
    p.encrypted.size = plainSize;
    p.channel = hash;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    return p;
}

/// Assert `sent` is a relay of `received`: the same ciphertext and channel hash, one hop spent, sent by us.
static void assertRelayedAsReceived(const meshtastic_MeshPacket &received, const meshtastic_MeshPacket *sent)
{
    TEST_ASSERT_NOT_NULL_MESSAGE(sent, "the frame was relayed");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_MeshPacket_encrypted_tag, sent->which_payload_variant, "the relay went out encrypted");
    TEST_ASSERT_EQUAL_MESSAGE(received.encrypted.size, sent->encrypted.size,
                              "the relay carries the received ciphertext; a re-encoded one drops the unknown field");
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(received.encrypted.bytes, sent->encrypted.bytes, received.encrypted.size,
                                     "the relay carries the received ciphertext byte for byte");
    TEST_ASSERT_EQUAL_MESSAGE(received.channel, sent->channel, "the relay carries the channel hash it arrived with");
    TEST_ASSERT_EQUAL_MESSAGE(received.hop_limit - 1, sent->hop_limit, "the relay spends one hop");
    TEST_ASSERT_EQUAL_MESSAGE(nodeDB->getLastByteOfNodeNum(LOCAL_NODE), sent->relay_node, "the relay names us as relayer");
}

// First receipt: the relay queued from RoutingModule during dispatch forwards the frame as received.
void test_readable_frame_is_relayed_with_its_received_ciphertext(void)
{
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    const meshtastic_MeshPacket received = makeChannelFrameWithUnknownField(REMOTE_NODE, NODENUM_BROADCAST, 0xADAF0001);

    runPipelineIngress(received);
    drainPhoneQueue();
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "a readable broadcast is relayed once");
    assertRelayedAsReceived(received, pipelineRadio->lastSent());
}

// An upgraded copy (more hops left than the one queued) replaces the queued relay. That path decodes
// the copy in place before relaying it, so it has to keep its own copy of the received frame.
void test_upgraded_copy_is_relayed_with_its_received_ciphertext(void)
{
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    const meshtastic_MeshPacket upgraded = makeChannelFrameWithUnknownField(REMOTE_NODE, NODENUM_BROADCAST, 0xADAF0002);

    // The lower-hop copy we heard first, its relay still waiting in the TX queue
    meshtastic_MeshPacket lower = upgraded;
    lower.hop_limit = upgraded.hop_limit - 1;
    pipelineRouter->remember(&lower);
    pipelineRadio->holdInTxQueue(REMOTE_NODE, upgraded.id);

    runPipelineIngress(upgraded);
    drainPhoneQueue();
    TEST_ASSERT_FALSE_MESSAGE(pipelineRadio->txQueueHolds(REMOTE_NODE, upgraded.id), "the queued lower-hop relay is replaced");
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "the upgraded copy is relayed");
    assertRelayedAsReceived(upgraded, pipelineRadio->lastSent());
}

void setup()
{
    pipelineHarnessCreate();
    UNITY_BEGIN();
    RUN_TEST(test_remote_admin_between_other_nodes_relays_in_every_mode);
    RUN_TEST(test_pki_unicast_between_strangers_relays_unless_mode_needs_identity);
    RUN_TEST(test_known_destination_satisfies_known_only_and_local_only);
    RUN_TEST(test_known_source_satisfies_known_only_and_local_only);
    RUN_TEST(test_known_party_on_a_foreign_channel_is_declined);
    RUN_TEST(test_unknown_channel_broadcast_relays_in_core_portnums_only);
    RUN_TEST(test_licensed_node_never_relays_opaque_traffic);
    RUN_TEST(test_licensed_node_relays_decoded_unless_a_party_is_known_unlicensed);
    RUN_TEST(test_opaque_relay_header_gates_hold);
    RUN_TEST(test_opaque_unicast_naming_us_as_next_hop_is_sent_on_without_one);
    RUN_TEST(test_opaque_unicast_is_carried_by_the_relay_after_its_next_hop);
    RUN_TEST(test_opaque_relay_carries_a_frame_once_unless_the_originator_repeats_it);
    RUN_TEST(test_relay_decision_ignores_signature_policy);
    RUN_TEST(test_readable_frame_is_relayed_with_its_received_ciphertext);
    RUN_TEST(test_upgraded_copy_is_relayed_with_its_received_ciphertext);
    const int result = UNITY_END();
    pipelineHarnessDestroy();
    exit(result);
}

void loop() {}

#else // XEdDSA or PKI excluded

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
