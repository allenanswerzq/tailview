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
        settings.maxRetransmitTimeout = std::chrono::milliseconds(1000);
        // 0.2 + 0.4 + 0.8 s, then a second each: about 12 s, as before.
        settings.maxRetransmitAttempts = 14;
        rtc::SetSctpSettings(settings);
    });
}

} // namespace rtcsettings
