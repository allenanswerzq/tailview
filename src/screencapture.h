#pragma once

// A VideoSource that is one of this desktop's screens. wlr-screencopy copies
// the screen, cursor included, into GPU buffers whenever something on it
// changes, and the VideoEncoder turns each copy into a frame on the GPU. A
// screen that holds still costs nothing. It runs on a thread of its own, with
// a Wayland connection of its own.

#include <memory>

#include "encodinggpu.h"
#include "hostparts.h"

class ScreenSource : public VideoSource {
public:
    // It encodes on the first of these GPUs that will at the time: a card's
    // memory may be full of something else.
    ScreenSource(const StreamRequest &request, const QList<EncodingGpu> &gpus);
    ~ScreenSource() override;

    bool start(Sink sink, QString *error) override;
    void requestKeyframe() override;
    void stop() override;

    struct Private;

private:
    std::unique_ptr<Private> d;
};
