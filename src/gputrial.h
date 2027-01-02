#pragma once

// Trying what a computer's GPUs encode, in a process of its own (see
// EncodingGpu::find).

#include <QStringList>

// tailview gpus: that process. Prints what it found as JSON.
int runGpus(const QStringList &arguments);
