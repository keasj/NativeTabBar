#include <windows.h>
#include <new>

#ifdef NATIVE_TABBAR_TESTS
bool AllowTestAllocation();
#endif

static void* TryAllocate(size_t size) noexcept {
#ifdef NATIVE_TABBAR_TESTS
    if (!AllowTestAllocation()) return nullptr;
#endif
    return HeapAlloc(GetProcessHeap(), 0, size ? size : 1);
}

void* operator new(size_t size, const std::nothrow_t&) noexcept {
    return TryAllocate(size);
}

void operator delete(void* memory, const std::nothrow_t&) noexcept {
    ::operator delete(memory);
}

void* operator new[](size_t size, const std::nothrow_t&) noexcept {
    return TryAllocate(size);
}

void operator delete[](void* memory, const std::nothrow_t&) noexcept {
    ::operator delete(memory);
}

void operator delete[](void* memory) noexcept {
    ::operator delete(memory);
}

void operator delete[](void* memory, size_t) noexcept {
    ::operator delete(memory);
}

void operator delete(void* memory) noexcept {
    if (memory) HeapFree(GetProcessHeap(), 0, memory);
}

void operator delete(void* memory, size_t) noexcept {
    ::operator delete(memory);
}
