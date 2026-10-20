#pragma once

// SEH-friendly memory helpers. We dereference signature-scanned function
// pointers and walk pointer chains through game-owned objects, so any wrong
// byte would otherwise be an access violation in the game process.

#include <windows.h>
#include <cstring>
#include <optional>
#include <string>

namespace fh6 {

// Run `fn()` under SEH. Returns false on access violations and similar.
// The body must contain no C++ destructible locals: __try doesn't unwind
// under /EHsc.
template <class Fn> bool seh_call(Fn&& fn) noexcept {
    __try {
        fn();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// True iff [addr, addr+size) lies in committed pages with read access and
// no PAGE_GUARD. One VirtualQuery, cheap enough for the hot path.
inline bool is_readable(const void* addr, std::size_t size) noexcept {
    if (!addr || size == 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & PAGE_GUARD) return false;
    constexpr DWORD ok = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & ok) == 0) return false;
    const auto* p  = static_cast<const std::byte*>(addr);
    const auto* re = static_cast<const std::byte*>(mbi.BaseAddress) + mbi.RegionSize;
    return p + size <= re;
}

// Out of line so the loads sit inside a call that seh_call's __try covers;
// clang only maps faults to the handler at call sites in the guarded range.
[[gnu::noinline]] inline void copy_bytes(void* dst, const void* src, std::size_t n) noexcept {
    std::memcpy(dst, src, n);
}

// is_readable() is only a snapshot: another thread can free or decommit the
// pages before the copy (the startup image scan hit exactly that on short-
// lived heap blocks and file views), so the copy itself runs under SEH too.
template <class T> bool safe_read(const void* addr, T& out) noexcept {
    if (!is_readable(addr, sizeof(T))) return false;
    return seh_call([&] { copy_bytes(&out, addr, sizeof(T)); });
}

// MSVC std::string (x64, 32 bytes):
//   [ 0..15] 16-byte SBO buffer (or heap pointer at +0 when cap >= 16)
//   [16..23] size
//   [24..31] capacity
inline std::optional<std::string> safe_read_msvc_string(const void* addr,
                                                        std::size_t max_size = 4096) noexcept {
    struct {
        std::byte sbo[16];
        std::uint64_t size;
        std::uint64_t cap;
    } hdr{};
    if (!safe_read(addr, hdr)) return std::nullopt;
    if (hdr.size > max_size) return std::nullopt;
    if (hdr.cap >= 16) {
        const void* data = nullptr;
        std::memcpy(&data, hdr.sbo, sizeof(void*));
        if (!data || !is_readable(data, hdr.size)) return std::nullopt;
        std::string out(hdr.size, '\0');
        char* dst = out.data();
        if (!seh_call([&] { copy_bytes(dst, data, hdr.size); })) return std::nullopt;
        return out;
    }
    if (hdr.size > 16) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(hdr.sbo), (std::size_t)hdr.size);
}

} // namespace fh6
