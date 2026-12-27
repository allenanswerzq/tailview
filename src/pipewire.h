#pragma once

// A connection to this computer's PipeWire, on a thread of its own, which
// everything it says comes on. It knows the desktop's speakers and which one
// the desktop plays to, and can have it play to another.

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>

struct pw_context;
struct pw_core;
struct pw_metadata;
struct pw_registry;
struct pw_thread_loop;
struct spa_hook;

class PipeWire {
public:
    // All of them on PipeWire's own thread.
    struct Handlers {
        // It is connected, and the speakers are known.
        std::function<void()> ready;
        // The desktop plays to another speaker.
        std::function<void()> speakerChanged;
        std::function<void(const std::string &why)> lost;
    };

    PipeWire();
    ~PipeWire();
    PipeWire(const PipeWire &) = delete;
    PipeWire &operator=(const PipeWire &) = delete;

    bool open(Handlers handlers, std::string *error);
    // Waits for the thread to end; no handler runs after it. What was made on
    // the core has to go in between: gone runs once the thread stands still.
    void close(const std::function<void()> &gone = {});

    // Keeps the thread from running while anything here is used from another.
    class Lock {
    public:
        explicit Lock(PipeWire &pipewire);
        ~Lock();

    private:
        pw_thread_loop *m_loop;
    };

    pw_core *core() const { return m_core; }
    // The name of the speaker the desktop plays to, or empty.
    const std::string &speaker() const { return m_speaker; }
    // The best speaker with another name than this, or empty.
    std::string speakerBesides(const std::string &name) const;
    // The one the user picked, as PipeWire keeps it, if any was. It is played
    // to while it is there.
    const std::optional<std::string> &picked() const { return m_picked; }
    void pick(const std::optional<std::string> &speaker);
    // As picked() has a speaker, by its name, and back.
    static std::string named(const std::string &name);
    static std::string nameOf(const std::string &picked);
    // Has a stream play to this speaker, whatever the others do, or where the
    // others do when it is empty.
    void playTo(uint32_t stream, const std::string &speaker);
    // Until PipeWire did what it was asked so far, for a moment at most.
    void settle();

private:
    struct Events;
    friend struct Events;
    struct Speaker {
        std::string name;
        int priority = 0;
    };

    void global(uint32_t id, const char *type, const std::map<std::string, std::string> &properties);
    void property(const char *key, const char *value);

    Handlers m_handlers;
    pw_thread_loop *m_loop = nullptr;
    pw_context *m_context = nullptr;
    pw_core *m_core = nullptr;
    pw_registry *m_registry = nullptr;
    pw_metadata *m_metadata = nullptr;
    uint32_t m_metadataId = 0;
    spa_hook *m_hooks = nullptr;
    int m_sync = 0;
    int m_synced = -1;
    int m_rounds = 0;
    std::map<uint32_t, Speaker> m_speakers;
    std::string m_speaker;
    std::optional<std::string> m_picked;
};
