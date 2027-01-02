#pragma once

// A GPU opened through Vulkan with what it takes to encode a screen, and no
// more, for FFmpeg to work on. FFmpeg would open every queue the GPU has and
// each extension it knows, and a driver sets memory aside for all of it:
// NVIDIA's some 75 MB more.

#include <QString>
#include <QStringList>

struct AVBufferRef;

namespace vulkandevice {

// The GPU at this render node as an AVHWDeviceContext, closed with its last
// reference. Null, with the reason in error, when it can't be had.
AVBufferRef *open(const QString &renderNode, QString *error);

// The drivers of this computer that know the GPU at this render node, by the
// names of their files in vulkan/icd.d. Vulkan loads every maker's driver for
// any one GPU, each with a compiler that takes its share of memory. None when
// whoever started Tailview picked drivers already, or none is found.
QStringList drivers(const QString &renderNode);
// Has Vulkan load only these from now on, or all of them for an empty list.
// Before there are threads, as it changes the environment.
void loadOnly(const QStringList &drivers);

} // namespace vulkandevice
