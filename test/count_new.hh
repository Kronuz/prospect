// operator new replaced for the program that includes it (once), counting the allocations its
// thread makes inside count_news(f).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

namespace count_new_detail {
inline thread_local bool counting = false;
inline thread_local std::uint64_t news = 0;
inline void* take(std::size_t n) {
	if (counting) { ++news; }
	void* p = std::malloc(n ? n : 1);
	if (!p) { throw std::bad_alloc(); }
	return p;
}
inline void* take(std::size_t n, std::align_val_t a) {
	if (counting) { ++news; }
	const std::size_t align = std::size_t(a);
	void* p = std::aligned_alloc(align, (n + align - 1) / align * align);
	if (!p) { throw std::bad_alloc(); }
	return p;
}
}  // namespace count_new_detail

void* operator new(std::size_t n) { return count_new_detail::take(n); }
void* operator new[](std::size_t n) { return count_new_detail::take(n); }
void* operator new(std::size_t n, std::align_val_t a) { return count_new_detail::take(n, a); }
void* operator new[](std::size_t n, std::align_val_t a) { return count_new_detail::take(n, a); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

// The allocations this thread makes while f runs.
template <class F>
std::uint64_t count_news(F&& f) {
	count_new_detail::news = 0;
	count_new_detail::counting = true;
	f();
	count_new_detail::counting = false;
	return count_new_detail::news;
}
