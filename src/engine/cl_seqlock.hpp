/*
 * Single-writer sequence lock for trivially copyable snapshots (status, meters, patchbay): the writer never waits,
 * readers retry while a write is in flight. No allocation, no mutex.
 */
#ifndef CROSSLINK_SEQLOCK_HPP
#define CROSSLINK_SEQLOCK_HPP

#include <atomic>
#include <cstring>
#include <type_traits>

namespace crosslink {

template <typename T>
class SeqLock {
    static_assert(std::is_trivially_copyable<T>::value, "SeqLock<T>: T must be trivially copyable");

public:
    SeqLock() { std::memset(static_cast<void *>(&v_), 0, sizeof(T)); }

    void store(const T &v) {
        const uint32_t s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        copy_out(&v_, &v);
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(s + 2u, std::memory_order_release);
    }

    /* true when a consistent copy was taken (false only under a writer storm: 64 tries) */
    bool load(T &out) const {
        for (int i = 0; i < 64; ++i) {
            const uint32_t s0 = seq_.load(std::memory_order_acquire);
            if ((s0 & 1u) != 0u) continue;
            copy_out(&out, &v_);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) == s0) return true;
        }
        return false;
    }

    uint32_t version() const { return seq_.load(std::memory_order_acquire); }

private:
    /* byte copy through volatile-free relaxed atomics would be ideal; a plain memcpy between fences is the
       classic seqlock (the torn copy is discarded by the sequence check) */
    static void copy_out(void *dst, const void *src) { std::memcpy(dst, src, sizeof(T)); }

    alignas(64) std::atomic<uint32_t> seq_{0u};
    alignas(64) T v_;
};

} /* namespace crosslink */
#endif
