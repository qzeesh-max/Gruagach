#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>

namespace gruagach {

struct TreiberNode {
    TreiberNode* next = nullptr;
};

namespace detail {

inline void cpu_relax() noexcept {
#if defined(__aarch64__)
    asm volatile("isb" ::: "memory");
#elif defined(__x86_64__)
    asm volatile("pause" ::: "memory");
#else
    asm volatile("" ::: "memory");
#endif
}

// Stack-local jittered exponential backoff (zero TLS, 100% async-signal-safe).
// Invoked only after a failed CAS so uncontended attempt-1 operations pay zero cost.
struct CasBackoff {
#if defined(__aarch64__)
    static constexpr std::uint32_t kMaxSpins = 32;
#else
    static constexpr std::uint32_t kMaxSpins = 64;
#endif

    std::uint32_t spins = 1;
    std::uint32_t rng = 0;

    explicit CasBackoff(std::uintptr_t seed) noexcept {
        rng = static_cast<std::uint32_t>(
            ((reinterpret_cast<std::uintptr_t>(&spins) >> 4) ^ seed ^ 0x9E3779B9U) | 1U);
    }

    void pause() noexcept {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        const std::uint32_t count = spins + (rng & (spins - 1));
        for (std::uint32_t i = 0; i < count; ++i) {
            cpu_relax();
        }
        if (spins < kMaxSpins) {
            spins <<= 1;
        }
    }
};

}  // namespace detail

// Lock-free intrusive Treiber stack using a 64-bit tagged pointer:
//   bits [0..47]  : 48-bit virtual address
//   bits [48..63] : 16-bit ABA generation counter
//
// GCC 16 on ARM64 does not lower 128-bit std::atomic to lock-free LDXP/STXP
// without libatomic fallback, so packing pointer + tag into 64 bits keeps
// every operation genuinely lock-free on hardware.
template <typename Node = TreiberNode, Node* Node::* NextMember = &TreiberNode::next>
class TreiberStack {
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "64-bit atomic must be lock-free for TreiberStack");

    static constexpr std::uint64_t kPtrBits = 48;
    static constexpr std::uint64_t kPtrMask = (std::uint64_t{1} << kPtrBits) - 1;

    static std::uint64_t pack(Node* ptr, std::uint16_t tag) noexcept {
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        assert((addr & ~kPtrMask) == 0 && "Pointer exceeds 48-bit virtual address space");
        return (static_cast<std::uint64_t>(tag) << kPtrBits) |
               static_cast<std::uint64_t>(addr & kPtrMask);
    }

    static Node* unpack_ptr(std::uint64_t value) noexcept {
        return reinterpret_cast<Node*>(static_cast<std::uintptr_t>(value & kPtrMask));
    }

    static std::uint16_t unpack_tag(std::uint64_t value) noexcept {
        return static_cast<std::uint16_t>(value >> kPtrBits);
    }

public:
    constexpr TreiberStack() noexcept = default;
    TreiberStack(const TreiberStack&) = delete;
    TreiberStack& operator=(const TreiberStack&) = delete;

    void push(Node* node) noexcept {
        assert(node != nullptr);
        std::uint64_t old = head_.load(std::memory_order_relaxed);
        detail::CasBackoff backoff(reinterpret_cast<std::uintptr_t>(node));
        for (;;) {
            node->*NextMember = unpack_ptr(old);
            const std::uint64_t desired =
                pack(node, static_cast<std::uint16_t>(unpack_tag(old) + 1));
            if (head_.compare_exchange_weak(old, desired,
                                            std::memory_order_release,
                                            std::memory_order_relaxed)) {
                return;
            }
            backoff.pause();
        }
    }

    void push_list(Node* list_head, Node* list_tail) noexcept {
        assert(list_head != nullptr && list_tail != nullptr);
        std::uint64_t old = head_.load(std::memory_order_relaxed);
        detail::CasBackoff backoff(reinterpret_cast<std::uintptr_t>(list_head));
        for (;;) {
            list_tail->*NextMember = unpack_ptr(old);
            const std::uint64_t desired =
                pack(list_head, static_cast<std::uint16_t>(unpack_tag(old) + 1));
            if (head_.compare_exchange_weak(old, desired,
                                            std::memory_order_release,
                                            std::memory_order_relaxed)) {
                return;
            }
            backoff.pause();
        }
    }

    Node* pop() noexcept {
        std::uint64_t old = head_.load(std::memory_order_acquire);
        detail::CasBackoff backoff(reinterpret_cast<std::uintptr_t>(this));
        for (;;) {
            Node* node = unpack_ptr(old);
            if (!node) {
                return nullptr;
            }
            Node* next = node->*NextMember;
            const std::uint64_t desired =
                pack(next, static_cast<std::uint16_t>(unpack_tag(old) + 1));
            if (head_.compare_exchange_weak(old, desired,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
                node->*NextMember = nullptr;
                return node;
            }
            backoff.pause();
        }
    }

    // Atomically detaches and returns the entire intrusive list while
    // advancing the ABA generation counter so concurrent pop() callers
    // never observe a stale matching tag.
    Node* take_all() noexcept {
        std::uint64_t old = head_.load(std::memory_order_acquire);
        detail::CasBackoff backoff(reinterpret_cast<std::uintptr_t>(this));
        for (;;) {
            Node* node = unpack_ptr(old);
            if (!node) {
                return nullptr;
            }
            const std::uint64_t desired =
                pack(nullptr, static_cast<std::uint16_t>(unpack_tag(old) + 1));
            if (head_.compare_exchange_weak(old, desired,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
                return node;
            }
            backoff.pause();
        }
    }

    // Read-only acquire load of head for append-only lists walked concurrently.
    Node* peek_acquire() const noexcept {
        return unpack_ptr(head_.load(std::memory_order_acquire));
    }

    // Read-only head inspection safe only when all mutators are quiesced
    // (such as inside a forked snapshot child process).
    Node* peek_unsafe() const noexcept {
        return unpack_ptr(head_.load(std::memory_order_relaxed));
    }

    bool empty() const noexcept {
        return unpack_ptr(head_.load(std::memory_order_acquire)) == nullptr;
    }

private:
    alignas(64) std::atomic<std::uint64_t> head_{0};
};

}  // namespace gruagach