#pragma once

#include "RadioPathService.h"
#include "mesh/generated/meshtastic/mesh.pb.h"

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)

#include "RadioPathHook.h"
#include "concurrency/Lock.h"
#include <memory>

/// A path as it is described on the link: without the frequency offset, which belongs to one device's crystal.
meshtastic_TransparentPath toTransparentPath(const RadioPath &path, uint8_t id, bool receive);

/**
 * The device's end of transparent mode on several paths: a client sets the paths (TransparentRequest), and gets back
 * what was placed, one result for each frame it sends, and each frame heard with its path (TransparentResponse).
 *
 * One client at a time, the last to set paths. Its paths live in RAM only, and end when it disconnects, when
 * transparent mode is turned off, or when the LoRa config moves path 0. TransparentRadio is the other end.
 */
class TransparentPaths
{
  public:
    TransparentPaths();
    ~TransparentPaths();

    void handleRequest(const void *client, const meshtastic_TransparentRequest &request);
    void clientGone(const void *client);

    bool hasResponse(const void *client);
    /// The next message for this client, if there is one.
    bool takeResponse(const void *client, meshtastic_TransparentResponse &out);

    /// Hand a received frame to the client that set the paths. Returns false, keeping nothing, if there is none.
    bool deliver(meshtastic_MeshPacket *p);

    /// RadioPathService reports the end of every transmit attempt here.
    void noteTxFinished(const meshtastic_MeshPacket &p, TxOutcome outcome);

    /// Main loop: places new paths, which reprograms the radio, and reports frames the TX queue gave up.
    void loop();

  private:
    struct State; // allocated by the first request, as few devices ever get one
    std::unique_ptr<State> state;
    concurrency::Lock lock;

    void place();
    void transmit(const void *client, const meshtastic_TransparentRequest_Transmit &request);
    void cancel(const void *client, uint32_t token);
    void endSession();
    void report(uint32_t generation, uint32_t token, meshtastic_TransparentTransmitResult_Status status, uint32_t airtimeMs);
};

extern TransparentPaths transparentPaths;

#endif
