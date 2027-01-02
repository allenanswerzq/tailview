#pragma once

// A GPU that encodes screens, and what it takes to have it do that.

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSize>
#include <QString>
#include <QStringList>

class QObject;

#include <cstdint>
#include <functional>
#include <vector>

struct EncodingGpu {
    enum class Way { Vaapi, Vulkan };

    QString renderNode;
    // The GPU to make the buffers on that the desktop copies its screen into:
    // the one the desktop draws on, where it says which.
    QString buffers;
    Way way = Way::Vaapi;
    // The one driver for Vulkan to load for it, by the name of its file in
    // vulkan/icd.d; empty to have Vulkan load every driver there is.
    QString driver;
    // "H265" and "H264", for each one it encodes, and the largest picture it
    // takes in each, where the driver says.
    QStringList codecs;
    QMap<QString, QSize> limits;
    // How a buffer may lie in memory for it, by DRM format.
    QHash<uint32_t, std::vector<uint64_t>> layouts;

    // What it calls itself, where there are several.
    QString name;

    // What to call it in the log.
    QString describe() const;

    // For another process of the host's.
    QJsonObject toJson() const;
    static EncodingGpu fromJson(const QJsonObject &object);

    using Found = std::function<void(const QList<EncodingGpu> &gpus)>;
    // Hands done those of these render nodes that encode, in the same order;
    // with none named, every one there is, in the order to prefer them. Each
    // has encoded a small picture from a buffer like the screen's, so a driver
    // that only says it can isn't believed. A process of its own finds out, as
    // some drivers never give back the memory they take, or crash, and a card
    // asleep takes seconds to wake. It stops looking when context goes.
    static void find(const QStringList &renderNodes, QObject *context, Found done);
};

// tailview gpus: that process. Prints what it found as JSON.
int runGpus(const QStringList &arguments);
