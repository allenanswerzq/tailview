#include "pipewire.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace {

constexpr int kSettleMs = 500;
constexpr char kPlaysTo[] = "default.audio.sink";
constexpr char kPicked[] = "default.configured.audio.sink";

} // namespace

struct PipeWire::Events {
    enum { Core, Registry, Metadata, Count };

    static void done(void *data, uint32_t id, int sequence) {
        auto *self = static_cast<PipeWire *>(data);
        if (id != PW_ID_CORE)
            return;
        self->m_synced = sequence;
        pw_thread_loop_signal(self->m_loop, false);
        // The first round brings what there is, the second what the desktop
        // says of its speakers.
        if (self->m_rounds > 0 && sequence == self->m_sync && --self->m_rounds == 0) {
            if (self->m_handlers.ready)
                self->m_handlers.ready();
        } else if (self->m_rounds > 0 && sequence == self->m_sync) {
            self->m_sync = pw_core_sync(self->m_core, PW_ID_CORE, 0);
        }
    }

    static void error(void *data, uint32_t id, int, int result, const char *message) {
        auto *self = static_cast<PipeWire *>(data);
        if (id == PW_ID_CORE && result == -EPIPE && self->m_handlers.lost)
            self->m_handlers.lost(message ? message : "");
    }

    static void global(void *data, uint32_t id, uint32_t, const char *type, uint32_t, const spa_dict *properties) {
        std::map<std::string, std::string> all;
        if (properties) {
            const spa_dict_item *item = nullptr;
            spa_dict_for_each(item, properties)
                all[item->key] = item->value ? item->value : "";
        }
        static_cast<PipeWire *>(data)->global(id, type, all);
    }

    static void globalRemove(void *data, uint32_t id) {
        auto *self = static_cast<PipeWire *>(data);
        self->m_speakers.erase(id);
        if (self->m_metadata && id == self->m_metadataId) {
            spa_hook_remove(&self->m_hooks[Metadata]);
            pw_proxy_destroy(reinterpret_cast<pw_proxy *>(self->m_metadata));
            self->m_metadata = nullptr;
        }
    }

    static int property(void *data, uint32_t subject, const char *key, const char *, const char *value) {
        if (subject == 0)
            static_cast<PipeWire *>(data)->property(key, value);
        return 0;
    }

    static const pw_core_events &core() {
        static const pw_core_events events = [] {
            pw_core_events events{};
            events.version = PW_VERSION_CORE_EVENTS;
            events.done = done;
            events.error = error;
            return events;
        }();
        return events;
    }
    static const pw_registry_events &registry() {
        static const pw_registry_events events = [] {
            pw_registry_events events{};
            events.version = PW_VERSION_REGISTRY_EVENTS;
            events.global = global;
            events.global_remove = globalRemove;
            return events;
        }();
        return events;
    }
    static const pw_metadata_events &metadata() {
        static const pw_metadata_events events = [] {
            pw_metadata_events events{};
            events.version = PW_VERSION_METADATA_EVENTS;
            events.property = property;
            return events;
        }();
        return events;
    }
};

PipeWire::PipeWire() : m_hooks(new spa_hook[Events::Count]{}) {}

PipeWire::~PipeWire() {
    close();
    delete[] m_hooks;
}

PipeWire::Lock::Lock(PipeWire &pipewire) : m_loop(pipewire.m_loop) {
    if (m_loop)
        pw_thread_loop_lock(m_loop);
}

PipeWire::Lock::~Lock() {
    if (m_loop)
        pw_thread_loop_unlock(m_loop);
}

bool PipeWire::open(Handlers handlers, std::string *error) {
    static const bool initialized = [] {
        pw_init(nullptr, nullptr);
        return true;
    }();
    (void)initialized;
    m_handlers = std::move(handlers);
    m_loop = pw_thread_loop_new("sound", nullptr);
    m_context = m_loop ? pw_context_new(pw_thread_loop_get_loop(m_loop), nullptr, 0) : nullptr;
    m_core = m_context ? pw_context_connect(m_context, nullptr, 0) : nullptr;
    if (!m_core) {
        if (error)
            *error = std::strerror(errno);
        close();
        return false;
    }
    pw_core_add_listener(m_core, &m_hooks[Events::Core], &Events::core(), this);
    m_registry = pw_core_get_registry(m_core, PW_VERSION_REGISTRY, 0);
    pw_registry_add_listener(m_registry, &m_hooks[Events::Registry], &Events::registry(), this);
    m_rounds = 2;
    m_sync = pw_core_sync(m_core, PW_ID_CORE, 0);
    if (pw_thread_loop_start(m_loop) < 0) {
        if (error)
            *error = std::strerror(errno);
        close();
        return false;
    }
    return true;
}

void PipeWire::close(const std::function<void()> &gone) {
    if (m_loop)
        pw_thread_loop_stop(m_loop);
    if (gone)
        gone();
    if (m_metadata) {
        spa_hook_remove(&m_hooks[Events::Metadata]);
        pw_proxy_destroy(reinterpret_cast<pw_proxy *>(m_metadata));
    }
    if (m_registry) {
        spa_hook_remove(&m_hooks[Events::Registry]);
        pw_proxy_destroy(reinterpret_cast<pw_proxy *>(m_registry));
    }
    if (m_core) {
        spa_hook_remove(&m_hooks[Events::Core]);
        pw_core_disconnect(m_core);
    }
    if (m_context)
        pw_context_destroy(m_context);
    if (m_loop)
        pw_thread_loop_destroy(m_loop);
    m_metadata = nullptr;
    m_registry = nullptr;
    m_core = nullptr;
    m_context = nullptr;
    m_loop = nullptr;
    m_speakers.clear();
}

void PipeWire::global(uint32_t id, const char *type, const std::map<std::string, std::string> &properties) {
    const auto value = [&properties](const char *key) {
        const auto found = properties.find(key);
        return found == properties.end() ? std::string() : found->second;
    };
    if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0 && value(PW_KEY_MEDIA_CLASS) == "Audio/Sink") {
        m_speakers[id] = {value(PW_KEY_NODE_NAME), std::atoi(value(PW_KEY_PRIORITY_SESSION).c_str())};
    } else if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 && value(PW_KEY_METADATA_NAME) == "default"
               && !m_metadata) {
        m_metadata = static_cast<pw_metadata *>(pw_registry_bind(m_registry, id, type, PW_VERSION_METADATA, 0));
        m_metadataId = id;
        if (m_metadata)
            pw_metadata_add_listener(m_metadata, &m_hooks[Events::Metadata], &Events::metadata(), this);
    }
}

void PipeWire::property(const char *key, const char *value) {
    // Without a key, everything said of the subject is gone.
    if (!key || std::strcmp(key, kPicked) == 0)
        m_picked = key && value ? std::optional<std::string>(value) : std::nullopt;
    if (!key || std::strcmp(key, kPlaysTo) == 0) {
        const std::string speaker = key && value ? nameOf(value) : std::string();
        if (speaker == m_speaker)
            return;
        m_speaker = speaker;
        if (m_rounds == 0 && m_handlers.speakerChanged)
            m_handlers.speakerChanged();
    }
}

std::string PipeWire::speakerBesides(const std::string &name) const {
    const Speaker *best = nullptr;
    for (const auto &[id, speaker] : m_speakers)
        if (speaker.name != name && (!best || speaker.priority > best->priority))
            best = &speaker;
    return best ? best->name : std::string();
}

void PipeWire::pick(const std::optional<std::string> &speaker) {
    if (m_metadata)
        pw_metadata_set_property(m_metadata, 0, kPicked, speaker ? "Spa:String:JSON" : nullptr,
                                 speaker ? speaker->c_str() : nullptr);
}

std::string PipeWire::named(const std::string &name) {
    return QJsonDocument(QJsonObject{{"name", QString::fromStdString(name)}}).toJson(QJsonDocument::Compact).toStdString();
}

std::string PipeWire::nameOf(const std::string &picked) {
    return QJsonDocument::fromJson(QByteArray::fromStdString(picked)).object().value("name").toString().toStdString();
}

void PipeWire::playTo(uint32_t stream, const std::string &speaker) {
    if (m_metadata)
        pw_metadata_set_property(m_metadata, stream, PW_KEY_TARGET_OBJECT, speaker.empty() ? nullptr : "Spa:String",
                                 speaker.empty() ? nullptr : speaker.c_str());
}

void PipeWire::settle() {
    if (!m_core)
        return;
    const int asked = pw_core_sync(m_core, PW_ID_CORE, 0);
    timespec until{};
    pw_thread_loop_get_time(m_loop, &until, int64_t(kSettleMs) * SPA_NSEC_PER_MSEC);
    while (m_synced != asked && pw_thread_loop_timed_wait_full(m_loop, &until) == 0) {
    }
}
