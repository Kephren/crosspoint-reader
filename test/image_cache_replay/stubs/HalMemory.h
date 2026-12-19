#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace HalMemory {
struct Heap {
  size_t freeBytes;
};
using PsramBuffer = std::unique_ptr<uint8_t[]>;
inline Heap getInternalHeap() { return {1024 * 1024}; }
inline Heap getPsramHeap() { return {0}; }
inline PsramBuffer allocatePsram(size_t bytes) { return std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[bytes]); }
}  // namespace HalMemory
