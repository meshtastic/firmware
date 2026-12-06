#pragma once

#include "meshtastic/channel.pb.h"
#include "meshtastic/mesh.pb.h"
#include <stdint.h>

// Max precision on a publicly-decryptable channel. CCPA "precise geolocation" = within a ~564m (1,850ft) radius.
// Precision is bit-truncation of latitude_i/longitude_i: the latitude cell stays ~constant in meters worldwide
// (~700m at 15 bits), while only the longitude cell varies - widest at the equator, narrowing toward the poles.
// 15 also matches the MQTT map-report public precision ceiling.
#define MAX_POSITION_PRECISION_PUBLIC_KEY 15

// Configured precision as-is; does NOT apply the public-key clamp -- use the channelIndex overload for the on-wire value.
uint32_t getPositionPrecisionForChannel(const meshtastic_Channel &channel);

// Durable on-wire precision: the stored value with the event-channel, DISABLED-role and public-key rules applied.
// Derived only from configuration, so this is the one safe to write back to a channel or to judge another node by.
uint32_t getStoredPositionPrecisionForChannel(uint8_t channelIndex);

// getStoredPositionPrecisionForChannel(), further clamped by any privacy zone we are inside. Use this for anything
// about to put our own position on the wire; never persist it.
uint32_t getPositionPrecisionForChannel(uint8_t channelIndex);

// No privacy zone is currently holding our precision down.
#define POSITION_PRIVACY_CLAMP_NONE UINT32_MAX

// Precision ceiling from a position privacy zone we are inside. Held in RAM and resolved at send time, so a zone costs no
// flash write, no radio reconfigure and no reboot. GeofenceModule owns the value; every send path reads it through
// getPositionPrecisionForChannel().
void setPositionPrivacyClamp(uint32_t precisionBits);
uint32_t getPositionPrivacyClamp();

// The channel our position goes out on: the lowest index with a non-zero on-wire precision (disabled and event
// channels never qualify). Returns false when position sharing is off on every channel.
bool findPositionChannel(uint8_t &channelIndex);

// Truncate a single latitude_i/longitude_i to `precision` significant bits, centered in the
// resulting grid cell (stable under GPS jitter). precision 0 or >=32 returns the value unchanged.
// The return is the coordinate (int32_t); the uint8_t overload only narrows the precision arg.
int32_t truncateCoordinate(int32_t coordinate, uint32_t precision);
int32_t truncateCoordinate(int32_t coordinate, uint8_t precision);
void applyPositionPrecision(meshtastic_Position &position, uint32_t precision);
bool applyPositionPrecision(meshtastic_MeshPacket &packet, uint32_t precision);
bool applyPositionPrecisionForChannel(meshtastic_MeshPacket &packet, uint8_t channelIndex);
