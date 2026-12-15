// forensics.cpp — 堆取证实现（见 forensics.hpp 铁律）
#include "forensics.hpp"
#include <cstdlib>
#include <cstring>
#include <atomic>

#ifdef _WIN32
#include <windows.h>
#endif

namespace ynx::forensics {

bool env_flag(const char* name) { return std::getenv(name) != nullptr; }

} // namespace ynx::forensics

// ---- 堆取证: 大块分配/释放日志（YURIS_HEAPLOG=1 启用；本机调试堆不可用，替代方案） ----
// 监视 ≥64KB 分配的存活集, delete 命中时打印 ra1..ra4（符号化用 addr2line/info symbol）。
#ifdef _WIN32
namespace heaplog_impl {
constexpr size_t kMaxLive = 4096;
std::atomic_flag g_lk = ATOMIC_FLAG_INIT;
void*        g_live[kMaxLive];
size_t       g_live_n = 0;
bool         g_on = false;
HANDLE       g_err = nullptr;
void ensure() {                       // 无分配；首次调用时填
    if (g_err == nullptr) {
        g_on = ynx::forensics::env_flag("YURIS_HEAPLOG");
        g_err = GetStdHandle(STD_ERROR_HANDLE);
    }
}
void emit(const char* line) {
    DWORD written = 0;
    WriteFile(g_err, line, (DWORD)strlen(line), &written, nullptr);
}
} // namespace heaplog_impl

void* operator new(size_t n) {
    void* p = std::malloc(n);
    if (!p) throw std::bad_alloc();
    heaplog_impl::ensure();
    if (heaplog_impl::g_on && n >= 65536 && heaplog_impl::g_live_n < heaplog_impl::kMaxLive) {
        while (heaplog_impl::g_lk.test_and_set(std::memory_order_acquire)) {}
        heaplog_impl::g_live[heaplog_impl::g_live_n++] = p;
        heaplog_impl::g_lk.clear(std::memory_order_release);
        char buf[96];
        std::snprintf(buf, sizeof buf, "[heap] new  %p size=%llu ra=%p\n",
                      p, (unsigned long long)n, __builtin_return_address(0));
        heaplog_impl::emit(buf);
    }
    return p;
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept {
    heaplog_impl::ensure();
    if (heaplog_impl::g_on && p && heaplog_impl::g_live_n > 0) {
        bool hit = false;
        while (heaplog_impl::g_lk.test_and_set(std::memory_order_acquire)) {}
        for (size_t i = 0; i < heaplog_impl::g_live_n; ++i)
            if (heaplog_impl::g_live[i] == p) {
                heaplog_impl::g_live[i] = heaplog_impl::g_live[--heaplog_impl::g_live_n];
                hit = true;
                break;
            }
        heaplog_impl::g_lk.clear(std::memory_order_release);
        if (hit) {
            char buf[256];
            std::snprintf(buf, sizeof buf, "[heap] del  %p ra3=%p ra4=%p\n",
                          p, __builtin_return_address(3), __builtin_return_address(4));
            heaplog_impl::emit(buf);
        }
    }
    std::free(p);
}
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, size_t) noexcept { ::operator delete(p); }
#endif // _WIN32
