// Counts the allocations a thread makes inside count_news(f), for the program that includes it
// (once). A plain build replaces every form of operator new; under ASan or TSan the sanitizer owns
// operator new, so its allocator's hooks count instead (malloc's allocations too).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define COUNT_NEW_HOOKS 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define COUNT_NEW_HOOKS 1
#endif
#endif

#ifdef COUNT_NEW_HOOKS
#include <pthread.h>
#include <sanitizer/allocator_interface.h>

#include <atomic>
#endif

namespace count_new_detail {
#ifdef COUNT_NEW_HOOKS
// The hooks run inside every thread's malloc, where a thread_local's first touch may itself
// allocate (macOS), so the counting thread and the count are plain atomics.
inline std::atomic<bool> counting = false;
inline std::atomic<pthread_t> counter{};
inline std::atomic<std::uint64_t> news = 0;
inline void on_malloc(const volatile void*, std::size_t) {
	if (counting.load(std::memory_order_relaxed) && pthread_equal(pthread_self(), counter.load(std::memory_order_relaxed))) { news.fetch_add(1, std::memory_order_relaxed); }
}
inline void on_free(const volatile void*) {}
inline void start() {
	static const bool installed = __sanitizer_install_malloc_and_free_hooks(&on_malloc, &on_free) != 0;
	if (!installed) {
		std::fputs("count_new: the sanitizer refused the malloc hooks\n", stderr);
		std::abort();
	}
	counter = pthread_self();
	news = 0;
	counting = true;
}
inline std::uint64_t stop() {
	counting = false;
	return news;
}
#else
inline thread_local bool counting = false;
inline thread_local std::uint64_t news = 0;
inline void start() {
	news = 0;
	counting = true;
}
inline std::uint64_t stop() {
	counting = false;
	return news;
}
inline void* take(std::size_t n) {
	if (counting) { ++news; }
	return std::malloc(n ? n : 1);
}
inline void* take(std::size_t n, std::align_val_t a) {
	if (counting) { ++news; }
	const std::size_t align = std::size_t(a);
	return std::aligned_alloc(align, (n + align - 1) / align * align);
}
inline void* take_or_throw(void* p) {
	if (!p) { throw std::bad_alloc(); }
	return p;
}
#endif
}  // namespace count_new_detail

#ifndef COUNT_NEW_HOOKS
void* operator new(std::size_t n) { return count_new_detail::take_or_throw(count_new_detail::take(n)); }
void* operator new[](std::size_t n) { return count_new_detail::take_or_throw(count_new_detail::take(n)); }
void* operator new(std::size_t n, std::align_val_t a) { return count_new_detail::take_or_throw(count_new_detail::take(n, a)); }
void* operator new[](std::size_t n, std::align_val_t a) { return count_new_detail::take_or_throw(count_new_detail::take(n, a)); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return count_new_detail::take(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return count_new_detail::take(n); }
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return count_new_detail::take(n, a); }
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return count_new_detail::take(n, a); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
#endif

// The allocations this thread makes while f runs.
template <class F>
std::uint64_t count_news(F&& f) {
	count_new_detail::start();
	f();
	return count_new_detail::stop();
}

// Whether count_news sees this build's allocations: a plain, an aligned and a nothrow new.
inline bool count_news_counts() {
	struct alignas(64) wide {
		char bytes[64];
	};
	const std::uint64_t n = count_news([] {
		int* volatile a = new int(1);
		delete a;
		wide* volatile b = new wide();
		delete b;
		int* volatile c = new (std::nothrow) int(2);
		delete c;
	});
	return n == 3;
}
