#pragma once

// Makes the buffers a desktop copies its screen into, in a process of its own
// that ends once it has handed them over. Making one takes the GPU's whole
// driver, with the compiler in it: some 30 MB that Mesa never gives back, for
// what the kernel then keeps by itself.

#include <QString>

#include <vector>

#include "gpubuffer.h"

namespace buffermaker {

// This many, on the GPU at this render node, as GpuBuffer::make has them.
// Empty when it can't. Takes some 20 ms.
std::vector<GpuBuffer> make(const QString &renderNode, uint32_t format, QSize size,
                            const std::vector<uint64_t> &layouts, int count);
// tailview-screen buffers: that process.
int run();

} // namespace buffermaker
