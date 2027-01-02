#pragma once

// What was copied on this computer, and a way to put something else there. A
// Clipboard is the desktop's own; the tests put in theirs.

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QString>

#include <functional>
#include <memory>

// Something copied, as far as it travels: its text, its HTML and its picture,
// where it has them.
struct Clip {
    // The most of it that travels: a screenshot of a large screen fits
    // several times.
    static constexpr qsizetype kMaxSize = 32 * 1024 * 1024;
    // Every text goes by this name, whatever its program called it.
    static constexpr char kText[] = "text/plain;charset=utf-8";

    struct Part {
        QByteArray type;
        QByteArray data;
    };

    // Tells it from everything else that was copied, on any computer, for as
    // long as it is passed on.
    QByteArray id;
    QList<Part> parts;
    // A password, as its program says.
    bool secret = false;
    // When it was copied, in ms on this computer's own clock.
    qint64 copiedAt = 0;

    static QByteArray newId();
    static bool isId(const QByteArray &id);
    qsizetype size() const;
    QByteArray text() const;
    // For the log, which says nothing of what it holds.
    QString describe() const;
    // All of it as one piece, for a process of its own.
    QByteArray packed() const;
    static Clip unpacked(const QByteArray &data);
};

// What to take of something offered as these types, each once: one text, HTML,
// and one picture. Programs offer the same thing in a dozen ways.
QList<QByteArray> typesToTake(const QList<QByteArray> &offered);

class Clipboard : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // The desktop's, or null and why: it has to let a program without a
    // window in use see the clipboard (ext-data-control).
    static std::unique_ptr<Clipboard> ofDesktop(QString *error);

    // Whether there is nothing on it at all.
    virtual bool isEmpty() const = 0;
    // What is on it, or empty when none of that travels, such as files.
    virtual QByteArray id() const = 0;
    // When that was copied. What was there before this program is taken for
    // copied as it started, unless it is a clip, which says.
    virtual qint64 copiedAt() const = 0;
    // Hands over what is on it now. Without parts when its program doesn't
    // give any, and not at all when something else is copied meanwhile.
    virtual void read(std::function<void(const Clip &clip)> done) = 0;
    virtual void put(const Clip &clip) = 0;
    // Takes it off again, if it was put there and still is.
    virtual void drop(const QByteArray &id) = 0;
    // What was put on it and still is, which goes with this program; without
    // parts when something else is.
    virtual Clip own() const = 0;

signals:
    // Something else is on it, or nothing any more. What put() puts there
    // isn't told of.
    void changed();
    // Another program's copy took the place of what put() put there.
    void replaced();
};
