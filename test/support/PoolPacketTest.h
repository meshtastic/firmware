#pragma once
// Test helpers for legacy stack-synthetic packets passed to APIs that now require checked pool
// ownership. Each call runs on a live pool envelope (empty sidecar = valid unbound packet) and
// copies the mutated packet back to the stack variable.

#include "MeshTypes.h"
#include "mesh/Router.h"
#include <unity.h>

static inline meshtastic_MeshPacket *poolCopyForTest(const meshtastic_MeshPacket *src)
{
    meshtastic_MeshPacket *pooled = packetPool.allocCopy(*src);
    TEST_ASSERT_NOT_NULL(pooled);
    return pooled;
}

static inline DecodeState testPerhapsDecode(meshtastic_MeshPacket *p, const RxContext *rx = nullptr)
{
    meshtastic_MeshPacket *pooled = poolCopyForTest(p);
    const DecodeState state = perhapsDecode(pooled, rx);
    *p = *pooled;
    packetPool.release(pooled);
    return state;
}

static inline meshtastic_Routing_Error testPerhapsEncode(meshtastic_MeshPacket *p)
{
    meshtastic_MeshPacket *pooled = poolCopyForTest(p);
    const meshtastic_Routing_Error err = perhapsEncode(pooled);
    *p = *pooled;
    packetPool.release(pooled);
    return err;
}

static inline RoutingAuthVerdict testPassesRoutingAuthGate(meshtastic_MeshPacket *p, const RxContext *rx = nullptr,
                                                           RxContext *authOut = nullptr)
{
    meshtastic_MeshPacket *pooled = poolCopyForTest(p);
    const RoutingAuthVerdict verdict = passesRoutingAuthGate(pooled, rx, authOut);
    *p = *pooled;
    packetPool.release(pooled);
    return verdict;
}
