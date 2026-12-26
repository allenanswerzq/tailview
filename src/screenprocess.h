#pragma once

// A VideoSource that has a process of its own share the screen: tailview
// screen, which copies and encodes it (ScreenSource) and hands back the frames.
// A graphics driver keeps the memory it took until its process ends, some of
// them over a hundred megabytes, and one that crashes takes its process along.
// This way both go when the viewer does, and the host stays small and up.

#include <memory>

#include "encodinggpu.h"
#include "hostparts.h"

class ScreenProcess : public VideoSource {
public:
    // Starts the process at once, while the viewer still connects, so a GPU
    // that takes a while to open is ready by the time the viewer is.
    ScreenProcess(const StreamRequest &request, const QList<EncodingGpu> &gpus);
    ~ScreenProcess() override;

    bool start(Sink sink, QString *error) override;
    void requestKeyframe() override;
    void stop() override;

private:
    struct Private;
    std::unique_ptr<Private> d;
};

// tailview screen: that process. Only a host can run it.
int runScreen();
