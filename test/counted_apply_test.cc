// A counted apply (docs/mechanisms/document-views.md): a document is views, so applying N
// documents of 128 terms allocates under one more per 10 terms than N documents of 16 terms
// (the buffers' blocks for the bytes, a debug build's check of repeats), on an inverting index (flush_threads = 1) and on one
// holding its documents whole (flush_threads = 2). operator new is counted on the applying
// thread, inside apply only.
#include "count_new.hh"
#include "owned_document.hh"
#include "text_field.hh"
#include "prospect/index.hh"
#include "faultlab/faultfs.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace faultlab = kronuz::faultlab;
using namespace prospect;

static int failures = 0;
#define CHECK(cond) \
	do { \
		if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); ++failures; } \
	} while (0)

namespace {

const std::array<char, 16> uuid = {'c', 'o', 'u', 'n', 't', 'e', 'd'};

// Document n's transaction: `terms` terms of the text field, each past the short-string size,
// three positions each, a value and a stored record, all in the transaction's storage.
transaction one(std::size_t n, std::size_t terms) {
	transaction t;
	t.fields = text_fields();
	owned_document d;
	d.key = "Q" + std::to_string(n);
	auto& f = d.field();
	for (std::size_t i = 0; i < terms; ++i) {
		f.terms.push_back({"term-" + std::to_string(i) + "-past-the-short-string-size", 3, {std::uint32_t(3 * i + 1), std::uint32_t(3 * i + 2), std::uint32_t(3 * i + 3)}});
		f.length += 3;
	}
	d.set(1, "v" + std::to_string(n));
	d.stored = "stored " + std::to_string(n);
	operation& o = t.ops.emplace_back();
	o.type = operation::replace_key;
	o.doc = d.view(t.storage);
	o.key = o.doc.key;
	return t;
}

// The allocations applying `docs` documents of `terms` terms makes, after as many unmeasured.
std::uint64_t applying(std::size_t threads, std::size_t terms, std::size_t docs) {
	faultlab::filesystem fs;
	faultlab::io io(fs);
	index::options o;
	o.keyed = true;
	o.auto_merge = false;
	o.flush_threads = threads;
	o.flush_min_docs = std::size_t(1) << 30;  // nothing flushes inside the counted applies
	o.buffer_share = std::uint64_t(1) << 32;
	auto ix = index::create(io, o, uuid);
	for (std::size_t n = 0; n < docs; ++n) { CHECK(ix.apply(one(n, terms), {}).result == verdict::accepted); }
	std::vector<transaction> ts;
	for (std::size_t n = docs; n < 2 * docs; ++n) { ts.push_back(one(n, terms)); }
	std::uint64_t news = 0;
	for (const auto& t : ts) {
		news += count_news([&] { CHECK(ix.apply(t, {}).result == verdict::accepted); });
	}
	CHECK(ix.buffered_count() == 2 * docs);
	return news;
}

}  // namespace

int main() {
	constexpr std::size_t docs = 400, few = 16, terms = 128;
	CHECK(count_news_counts());  // the counter sees this build's allocations
	for (std::size_t threads : {std::size_t(1), std::size_t(2)}) {
		const std::uint64_t base = applying(threads, few, docs), many = applying(threads, terms, docs);
		const std::uint64_t added = many > base ? many - base : 0, more_terms = docs * (terms - few);
		std::printf("flush_threads %zu: %zu documents, %zu terms: %llu allocations, %zu terms: %llu (+%llu for %llu more terms)\n", threads, docs, few,
			(unsigned long long)base, terms, (unsigned long long)many, (unsigned long long)added, (unsigned long long)more_terms);
		CHECK(added * 10 < more_terms);  // under one per 10 terms: none per term
	}
	std::printf("%s\n", failures ? "counted_apply: FAILED" : "counted_apply: ok");
	return failures ? 1 : 0;
}
