#pragma once

// Plays a watched computer's sound on this one: where a session leaves what
// it hears (SoundOutput), and the one that has the desktop play it. It plays
// to whichever speaker the desktop does, but never to the one this computer
// has for its own viewers: two computers watching each other would hear the
// same sound go round for good.

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include "pipewire.h"

class SoundOutput {
public:
    // Fills in what plays next, and says how fast to go on (SoundReceiver::read).
    // Runs on the output's own thread.
    using Read = std::function<double(float *samples, size_t frames)>;

    virtual ~SoundOutput() = default;
    // Plays, or rests, and costs the desktop nothing meanwhile.
    virtual void setPlaying(bool playing) = 0;
    // The desktop's sound went away, and this with it.
    virtual bool lost() const = 0;
};

struct pw_stream;
struct spa_hook;

class SoundPlayer : public SoundOutput {
public:
    // Null, with why, when there is nothing here to play with.
    static std::unique_ptr<SoundPlayer> make(Read read, std::string *error);
    ~SoundPlayer() override;

    void setPlaying(bool playing) override;
    bool lost() const override { return m_lost; }

private:
    struct Events;
    friend struct Events;

    explicit SoundPlayer(Read read);
    void makeStream();
    void chooseSpeaker();
    void play();

    Read m_read;
    PipeWire m_pipewire;
    pw_stream *m_stream = nullptr;
    std::unique_ptr<spa_hook> m_hook;
    std::atomic<bool> m_lost{false};
    bool m_playing = true;
    // The speaker the desktop played to last, other than this computer's own.
    std::string m_speaker;
    // Whether the stream was sent past that one.
    bool m_sent = false;
    double m_rate = 1;
};
