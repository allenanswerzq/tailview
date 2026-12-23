#include "rtcsettings.h"

#include <QByteArray>
#include <QtGlobal>

#include <rtc/global.hpp>

#include <chrono>
#include <mutex>
#include <string>

namespace rtcsettings {

void apply() {
    static std::once_flag once;
    std::call_once(once, [] {
        const QByteArray level = qgetenv("TAILVIEW_RTC_LOG");
        rtc::LogLevel wanted = rtc::LogLevel::Error;
        if (level == "warning")
            wanted = rtc::LogLevel::Warning;
        else if (level == "info")
            wanted = rtc::LogLevel::Info;
        else if (level == "debug")
            wanted = rtc::LogLevel::Debug;
        rtc::InitLogger(wanted, [](rtc::LogLevel, std::string message) { qWarning("rtc: %s", message.c_str()); });

        rtc::SctpSettings settings;
        // A lost key is sent again once an answer is overdue, as the
        // connection's own round trips say, but no sooner than this. The
        // usual 200 ms is felt on a quick connection.
        settings.minRetransmitTimeout = std::chrono::milliseconds(50);
        // Before the first round trip is known. The usual second made the
        // first shortcut after a reconnect that much late, if it was lost.
        settings.initialRetransmitTimeout = std::chrono::milliseconds(200);
        settings.maxRetransmitTimeout = std::chrono::milliseconds(1000);
        // 0.05 + 0.1 + 0.2 + 0.4 + 0.8 s, then a second each: about 12 s.
        settings.maxRetransmitAttempts = 16;
        rtc::SetSctpSettings(settings);
        // One stream and its two channels don't need the usual thread for
        // each of the CPU's, all with memory of their own.
        rtc::SetThreadPoolSize(4);
    });
}

} // namespace rtcsettings
