#pragma once

// The speaker "Tailview" that a watched computer plays to. While it is there
// the desktop plays everything to it, and the computer's own speakers are
// quiet: whoever watches hears it where they are. Once it goes, or should the
// host crash, the desktop plays to the speaker it had before.

#include <memory>
#include <optional>
#include <string>

#include "hostparts.h"
#include "pipewire.h"

class SoundEncoder;
struct pw_stream;
struct spa_hook;

class SoundSink : public SoundSource {
public:
    SoundSink();
    ~SoundSink() override;

    bool start(Sink sink, QString *error) override;
    void stop() override;

private:
    struct Events;
    friend struct Events;

    void makeSpeaker();
    void play();

    Sink m_sink;
    PipeWire m_pipewire;
    std::unique_ptr<SoundEncoder> m_encoder;
    pw_stream *m_stream = nullptr;
    std::unique_ptr<spa_hook> m_hook;
    // The speaker the user had picked, to be picked again; nothing in it when
    // none was, and nothing at all when this one has nothing to put back.
    std::optional<std::optional<std::string>> m_before;
};
