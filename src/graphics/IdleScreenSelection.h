#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace graphics
{

// Keep a numeric choice attached to its frame until reboot or an explicit new selection.
template <typename Frame> class IdleScreenSelection
{
  public:
    void reset() { initialized = false; }

    template <typename FrameAt> void update(std::optional<uint32_t> configured, size_t count, FrameAt frameAt)
    {
        if (!initialized || configured != selection) {
            selection = configured;
            target.reset();
            initialized = true;
            if (selection && *selection < count)
                target = frameAt(*selection);
        }
        position = -1;
        if (target) {
            for (size_t i = 0; i < count; ++i) {
                if (frameAt(i) == *target) {
                    position = i;
                    break;
                }
            }
        }
    }

    int getPosition() const { return position; }

  private:
    bool initialized = false;
    std::optional<uint32_t> selection;
    std::optional<Frame> target;
    int position = -1;
};

} // namespace graphics
