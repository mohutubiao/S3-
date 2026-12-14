#ifndef PSRAM_ALLOCATOR_H
#define PSRAM_ALLOCATOR_H

#include <esp_heap_caps.h>
#include <esp_log.h>

#include <cstddef>
#include <cstdlib>

// CPU-only audio buffers prefer PSRAM; DMA buffers and task control blocks use their own
// allocators.
template <typename T>
struct PsramAllocator {
    using value_type = T;

    PsramAllocator() = default;
    template <typename U>
    PsramAllocator(const PsramAllocator<U>&) noexcept {}

    T* allocate(std::size_t n) {
        void* p = heap_caps_malloc_prefer(n * sizeof(T), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (p == nullptr) {
            ESP_LOGE("PsramAllocator", "分配 %u 字节失败", (unsigned)(n * sizeof(T)));
            abort();
        }
        return static_cast<T*>(p);
    }
    void deallocate(T* p, std::size_t) noexcept { heap_caps_free(p); }

    template <typename U>
    bool operator==(const PsramAllocator<U>&) const noexcept {
        return true;
    }
    template <typename U>
    bool operator!=(const PsramAllocator<U>&) const noexcept {
        return false;
    }
};

#endif  // PSRAM_ALLOCATOR_H
